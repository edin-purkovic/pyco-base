// minimap.cpp - the strip down the view's far edge: a scaled picture of the
// file, and a second way to scroll it.
//
// Three things decide the shape of this file, and each of them is a constraint rather than a
// preference.
//
//  - **It draws blocks, not text.** pyco base rasterises real outlines at the em it is given, so a
//    three-point em is mud and a size table per view. One rect per token run per line is what
//    every minimap falls back to below about a pixel a character.
//  - **Its unit is the line, not the row.** Drawing a wrapped line's continuation rows needs to
//    know which bytes fall on each of them, which is the laid-out paragraph, which exists only for
//    the lines the viewport is showing. Laying the window's lines out to find their wrap points is
//    exactly the per-frame document walk the view is written to avoid.
//  - **It shows a bounded window, never the document.** The strip holds `strip height / line
//    height` lines and that is its cost whatever the file is - the same bound the view's rows
//    have, and the reason a million-line file draws a minimap at all.
//
// `_minimap_place` is the one answer to where the window sits, and the draw, the viewport box, the
// press and the drag all read it. The gutter is why: the width, the drawing and the press zones
// each measuring the columns for themselves is precisely how a provider's mark came out half in
// the padding beside the column reserved for it.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        // The next visible line after this one, and the one before it: **one lookup each, whatever
        // is folded in between**. That is what "the window is filled by stepping rows" means, and
        // it is the whole reason the strip's cost is the strip's height rather than the file's
        // size. A hidden line has no rows, so the row after this line's last is already the first
        // row of the next line that has any - and the map's walk lands on that line by
        // construction. Stepping *lines* and testing each for rows reads the same on the screen
        // and walks a folded run one line at a time: a fold hiding fifty thousand lines inside the
        // window is fifty thousand Fenwick descents a frame, three times over (the count, the
        // press and the draw). Asked from a hidden line the same lookup answers with the next
        // visible one, so a caller never has to know which kind it is holding.
        static uint32_t _minimap_next(const _line_map_t &map, uint32_t line, uint32_t line_count)
        {
            uint32_t row = _line_map_row_of(map, line) + _line_map_rows(map, line);
            if (row >= map.total_rows)
            {
                return line_count;
            }
            uint32_t next = _line_map_line_at(map, row, nullptr);
            return next > line ? next : line_count;
        }

        static uint32_t _minimap_previous(const _line_map_t &map, uint32_t line, bool *found)
        {
            uint32_t row = _line_map_row_of(map, line);
            *found = row > 0;
            return row ? _line_map_line_at(map, row - 1, nullptr) : line;
        }

        // **The strip's rows**: a line each, but a line the view cuts a row each of
        // its byte-rows, as many as the map gives its text - which it counted from the line's length,
        // so a strip row of a long line is found without laying anything out. A step forward or back
        // is a row inside the line, else the next or the previous visible line.
        //
        // Where the view wraps, a long line is a strip row a byte-row too - the strip
        // shows bytes, and a wrapped row's breaks are known only for the rows laid out - placed against
        // the view's rows through the line's tree.
        static uint32_t _minimap_rows(const _code_frame_t &frame, uint32_t line) { return frame.wraps ? _code_line_rows(frame, line) : maximum(_code_text_rows(frame, line), 1u); }

        static bool _minimap_step(const _code_frame_t &frame, uint32_t *line, uint32_t *row)
        {
            if (*row + 1 < _minimap_rows(frame, *line))
            {
                (*row)++;
                return true;
            }
            uint32_t next = _minimap_next(frame.state->map, *line, frame.line_count);
            if (next >= frame.line_count)
            {
                return false;
            }
            *line = next;
            *row = 0;
            return true;
        }

        static bool _minimap_step_back(const _code_frame_t &frame, uint32_t *line, uint32_t *row)
        {
            if (*row)
            {
                (*row)--;
                return true;
            }
            bool found = false;
            uint32_t previous = _minimap_previous(frame.state->map, *line, &found);
            if (!found)
            {
                return false;
            }
            *line = previous;
            *row = _minimap_rows(frame, previous) - 1;
            return true;
        }

        // The strip rows from `first`'s row `first_row`, up to `capacity`.
        static uint32_t _minimap_count(const _code_frame_t &frame, uint32_t first, uint32_t first_row, uint32_t capacity, uint32_t *last)
        {
            const _line_map_t &map = frame.state->map;
            uint32_t held = 0;
            uint32_t reached = first;
            uint32_t line = first;
            uint32_t row = first_row;
            if (line < frame.line_count && !_line_map_rows(map, line))
            {
                line = _minimap_next(map, line, frame.line_count); // only ever the first, and only if a caller handed one in
                row = 0;
            }
            while (line < frame.line_count && held < capacity)
            {
                held++;
                reached = line;
                if (!_minimap_step(frame, &line, &row))
                {
                    break;
                }
            }
            if (last)
            {
                // The **line index** the window reaches, which is not `first + count` the moment a
                // fold is inside it: it is what the highlighter is asked to chain as far as, and a
                // count would ask for a line short of the strip's own last one.
                *last = reached;
            }
            return held;
        }

        // The `back`-th strip row **above** `from`'s row `*row`, which it is left at; `*taken` the rows it stepped, short
        // where there is nothing above - the window is already at the top of the file.
        static uint32_t _minimap_back(const _code_frame_t &frame, uint32_t from, uint32_t back, uint32_t *row, uint32_t *taken)
        {
            uint32_t line = from;
            uint32_t stepped = 0;
            while (stepped < back && _minimap_step_back(frame, &line, row))
            {
                stepped++;
            }
            *taken = stepped;
            return line;
        }

        // **The strip position of a place in the map's rows**: the strip row the map's row `map_row` is on
        // - its line, and its byte-row where the view cuts it - and how far through that strip row the place is, in
        // [0, 1], given the place's `fraction` of its map row. One continuous number across rows, whatever they are:
        //  - a text row of a line the view does not wrap is its strip row, and the fraction is its own;
        //  - a wrapped byte-row is one strip row over its visual rows, so the fraction is how far through them the place
        //    is: the visual row inside the byte-row, and its fraction, over the byte-row's visual rows;
        //  - a section's rows have no strip row: those above a line are the start of its first, those below the end of
        //    its last - so the strip stands still while the view crosses them, and meets its neighbours at both ends.
        static float64_t _minimap_position(const _code_frame_t &frame, uint32_t map_row, float64_t fraction, uint32_t *line, uint32_t *row)
        {
            uint32_t within = 0;
            *line = _line_map_line_at(frame.state->map, map_row, &within);
            uint32_t rows = _minimap_rows(frame, *line);
            uint32_t text_within = 0;
            if (!_code_row_is_text(frame, *line, within, &text_within))
            {
                uint32_t above = 0;
                _code_section_rows(frame, *line, &above);
                *row = within < above ? 0 : rows - 1;
                return within < above ? 0.0 : 1.0;
            }
            uint32_t sub = 0;
            *row = minimum(_code_visual_find(frame, *line, text_within, &sub), rows - 1);
            if (!frame.wraps)
            {
                return fraction;
            }
            // A line of one byte-row is all of its text rows - the map's, the count the view scrolls in; asked of its wrap
            // tree instead, a line the tree counts as 21 rows while the map holds 19 put the view's top a fraction of a line
            // off the box's. A long line's byte-row is its tree's share, which the map's rows for the line add up.
            uint32_t visual = rows == 1 ? 0u : _code_visual_rows(frame, *line, *row);
            visual = visual ? visual : maximum(_code_text_rows(frame, *line), 1u);
            float64_t through = ((float64_t)sub + fraction) / (float64_t)visual;
            return through < 0.0 ? 0.0 : (through > 1.0 ? 1.0 : through);
        }

        _minimap_place_t _minimap_place(const _code_frame_t &frame, const viewport_t &viewport)
        {
            _minimap_place_t place = {};
            if (!frame.options.minimap.enabled || frame.minimap_points <= 0.0f || frame.minimap_line <= 0.0f)
            {
                return place;
            }
            float32_t bar = frame.scrollbar_points;
            place.strip = {(float32_t)viewport.size.x - bar - frame.minimap_points, 0.0f, frame.minimap_points, (float32_t)viewport.size.y};
            if (place.strip.width < 1.0f || place.strip.height < frame.minimap_line)
            {
                return place;
            }
            place.present = true;
            // Through the door into the cast's own range: what bounds it is the line's whole device pixels
            // where it comes in (`code_editor`), so the strip holds at most its pixel rows - and the window at most two
            // rows more, cut by the strip's top and its foot.
            int64_t capacity = 1;
            float_to_integer(place.strip.height / frame.minimap_line, 1, UINT32_MAX, &capacity);
            place.capacity = (uint32_t)capacity;

            const _code_view_state_t *state = frame.state;
            float64_t rows = (float64_t)state->map.total_rows;
            float64_t row = (float64_t)frame.row_points;
            float64_t viewport_rows = row > 0.0 ? (float64_t)viewport.size.y / row : 0.0;
            // The ratio is over **the room the container scrolls in**, which is the same number the
            // core's own thumb beside it is a ratio of: `content_height - viewport`, the page past
            // the last line included when `no_scroll_past_end` leaves it there. Measured against
            // the document's rows less the viewport's instead - which is what the
            // first cut did - the strip reaches its end while the view still has a page to go, so
            // the box stops moving and the code carries on under it. That is exactly what "the
            // minimap is out of sync" looks like, and it is the one number that fixes it.
            // ... find's room above line 1 included: the viewport is in the text's points, so the container's offset
            // is it plus the room, and the ratio is of that, as the thumb's is.
            float64_t room = (float64_t)_code_find_room(frame);
            float64_t content = _code_content_height(frame, viewport.size.y);
            place.scroll_span = maximum(1.0, content - (float64_t)viewport.size.y);
            float64_t ratio = (viewport.offset_y + room) / place.scroll_span;
            ratio = ratio < 0.0 ? 0.0 : (ratio > 1.0 ? 1.0 : ratio);

            // There are two cases and they want opposite orderings, which is the whole of what
            // follows: a file that **fits** on the strip pins the window and places the box on the
            // lines it shows, and a file that does not places the box and derives the window from
            // it. One formula for both is what put the box over blank strip in the first case.
            if (rows > viewport_rows)
            {
                place.box_height = minimum(place.strip.height, maximum((float32_t)viewport_rows * frame.minimap_line, CODE_MINIMAP_BOX_MINIMUM));
            }
            uint32_t within = 0;
            uint32_t top_line = _line_map_line_at(state->map, 0, &within);
            uint32_t whole_last = 0;
            uint32_t whole = _minimap_count(frame, top_line, 0, place.capacity, &whole_last);
            if (whole < place.capacity)
            {
                // **The whole file is on the strip**, so nothing slides and the window is pinned at
                // its first line - and then the box cannot be a proportion of the strip's *height*,
                // because the file only occupies the top of it. It is a proportion of the
                // document, which on a strip that is a direct scale of one is the same thing said
                // simply: `minimap_line` points here for every `row_points` there. Placed the other
                // way the box sits over blank strip below the last line while the view is showing
                // code, which is what it looked like.
                float64_t scale = (float64_t)frame.minimap_line / row;
                place.first = top_line;
                place.count = whole;
                place.last = whole_last;
                // The box on the lines shown, from line 1's top: the room above it has no strip rows to stand on, so a
                // ratio of 0 here is line 1's top and the room is the scroll's alone.
                place.scroll_base = room;
                place.scroll_span = maximum(1.0, place.scroll_span - room);
                place.travel = (float32_t)(place.scroll_span * scale);
                place.box_y = (float32_t)(maximum(viewport.offset_y, 0.0) * scale);
                return place;
            }
            // It does not fit, so the window slides - and here **the box is placed first and the
            // window derived from it**, which is the one ordering that makes the two agree. The
            // other way round a long file's window slides under the box by very nearly the amount
            // the box would have moved, so the box hardly moves at all and solving it back for a
            // scroll is ill-conditioned exactly where a person drags hardest.
            place.travel = maximum(0.0f, place.strip.height - place.box_height);
            float64_t box_top = (float64_t)place.travel * ratio; // the window is placed from this, not from its float32 copy: one float32 step back in a frame that moved under it is a step back
            place.box_y = (float32_t)box_top;

            // **The window under the box**. The view's own first row and its fraction - one tolerance,
            // the view's, so a top a hair under a row's top is that row here as it is there - give the strip row the
            // view's top is in and how far through it; that row is drawn with that fraction exactly at the box's top,
            // and the window starts as many whole rows above it as reach the strip's top. Every number in it moves one
            // way while the offset grows, so the content does - and it is snapped to a device pixel once, for the
            // whole strip, so each row lands on a pixel and keeps its height. Measured the other way round - the row
            // the view is on, stepped back by the box's whole lines - two floors of two numbers growing at different
            // rates stepped the content back a line each time the second ticked alone, which is the jitter.
            //
            // **Where the view's rows and the strip's part** - a line wrapped into more visual rows than it has strip
            // rows, a section's rows, which have none - the strip row the view's top is in stays under the box's top
            // while the view crosses it, so the strip's content moves down with the box, more slowly, and never hops.
            //
            // **At the foot the window simply runs out.** With the page past the end, the last line comes to the box's
            // top with blank strip below it, as the view shows it; with `no_scroll_past_end` the end of a plain file
            // lands on the strip's end. Pulled back to fill the strip instead, the window stood still while the box
            // slid on, and in a wrapped or folded file the two placements took turns.
            float64_t line = (float64_t)frame.minimap_line;
            uint32_t view_row = 0;
            if (row > 0.0 && rows > 0.0)
            {
                int64_t row_index = 0;
                float_to_integer(floor((viewport.offset_y + CODE_SCROLL_SAME) / row), 0, (int64_t)rows - 1, &row_index);
                view_row = (uint32_t)row_index;
            }
            float64_t fraction = row > 0.0 ? viewport.offset_y / row - (float64_t)view_row : 0.0;
            fraction = fraction < 0.0 ? 0.0 : (fraction > 1.0 ? 1.0 : fraction);
            uint32_t view_line = 0;
            uint32_t view_strip_row = 0;
            float64_t through = _minimap_position(frame, view_row, fraction, &view_line, &view_strip_row);
            float64_t drawn_at = box_top - through * line; // where the view's strip row is drawn, points in the strip
            int64_t above = 0;
            float_to_integer(ceil(drawn_at / line), 0, (int64_t)place.capacity + 1, &above); // the rows above it that reach the strip's top
            uint32_t taken = 0;
            place.first_row = view_strip_row;
            place.first = _minimap_back(frame, view_line, (uint32_t)above, &place.first_row, &taken);
            float64_t scale = (float64_t)maximum(frame.scale, 0.001f);
            float64_t line_pixels = floor(line * scale + 0.5); // whole where the line comes in (`code_editor`)
            float64_t offset_pixels = floor((drawn_at - (float64_t)taken * line) * scale + 0.5);
            if (offset_pixels > 0.0)
            {
                offset_pixels = 0.0; // the top of the file: there is nothing above it, so the window is pinned at its first row
            }
            else if (offset_pixels <= -line_pixels && _minimap_step(frame, &place.first, &place.first_row))
            {
                offset_pixels += line_pixels; // rounded to a whole line above the strip: that row does not reach it
            }
            place.offset = (float32_t)(offset_pixels / scale);
            uint32_t reach = place.capacity;
            while (reach < place.capacity + 2 && (float64_t)place.offset + (float64_t)reach * line < (float64_t)place.strip.height)
            {
                reach++;
            }
            place.count = _minimap_count(frame, place.first, place.first_row, reach, &place.last);
            return place;
        }

        // The index-th strip row of the window, and its byte-row in `*row`: what a press on the strip
        // landed on. A bounded walk - the index is clamped to the rows the strip actually drew, so a
        // press on the blank below the last one lands on the last one - and it skips a folded run in
        // one lookup exactly the way the fill does.
        static uint32_t _minimap_line_at(const _code_frame_t &frame, const _minimap_place_t &place, uint32_t index, uint32_t *row)
        {
            uint32_t wanted = place.count ? minimum(index, place.count - 1) : 0;
            uint32_t line = place.first;
            *row = place.first_row;
            for (uint32_t seen = 0; seen < wanted; seen++)
            {
                if (!_minimap_step(frame, &line, row))
                {
                    break;
                }
            }
            return line;
        }

        void _minimap_press(_code_frame_t *frame, vector2_t viewport)
        {
            _code_view_state_t *state = frame->state;
            scroll_offset_t at = _code_scroll(frame);
            viewport_t window = {at.x, at.y, viewport, frame->scale};
            _minimap_place_t place = _minimap_place(*frame, window);
            if (!place.present || !(frame->row_points > 0.0f))
            {
                return;
            }
            item_t strip = interaction(frame->builder, child_id(frame->id, "minimap"));
            // **The strip is a part of the view**, `no_blur` so that its press takes the keyboard from
            // nothing: at the end of its gesture - a click, or the end of its own drag - it gives the
            // view the keyboard, as a row gives it to its tree. Never at the press,
            // and whether or not there is anything to scroll.
            if ((strip.clicked || strip.drag_ended) && !frame->focused)
            {
                focus(frame->builder, frame->id, focus_reason_t::pointer);
            }
            if (place.travel <= 0.0f)
            {
                return; // the content fits: there is no box and nothing to scroll
            }
            if (!strip.pressed && !strip.held)
            {
                return;
            }
            float32_t y = strip.pointer.y / strip.scale; // last frame's pixels, by the scale they were solved at
            if (strip.pressed)
            {
                if (y >= place.box_y && y < place.box_y + place.box_height)
                {
                    state->minimap_grab = y - place.box_y; // picked up where it was grabbed
                }
                else
                {
                    // The **track**, and here a minimap parts company with a slider on purpose: a
                    // slider's track is an abstract range, so jumping the handle to the pointer is
                    // the only thing a press there can mean - but a minimap's track is a picture of
                    // the file, and pressing a thing you can see means *that* thing. So the press
                    // goes to the line it landed on, centred, and the grab is then whatever
                    // reproduces that scroll from this same pointer, which hands the press over to
                    // the drag below with no jump between them.
                    //
                    // **The grab is not clamped to the box.** It is the distance from the box's top
                    // to the pointer, and a track press leaves the pointer well outside the box by
                    // construction: the box is where the document says it is and the pointer is
                    // where the line was. Clamping it was the first cut's bug - it threw the press
                    // and the drag onto two different scrolls, and the press then jumped somewhere
                    // neither of them meant. Held rather than clamped, the box tracks the pointer's
                    // motion exactly, which is all "picked up where it was grabbed" ever meant.
                    // The row under the pointer, read through the window's cut top: the first row is drawn
                    // at `offset`, partly above the strip, so a press at the strip's top is on it.
                    int64_t index = 0;
                    float_to_integer(floor(((float64_t)y - (float64_t)place.offset) / (float64_t)frame->minimap_line), 0, (int64_t)UINT32_MAX, &index);
                    uint32_t cut = 0;
                    uint32_t line = _minimap_line_at(*frame, place, (uint32_t)index, &cut);
                    float64_t row = cut ? (float64_t)(_code_text_row(*frame, line) + _code_visual_before(*frame, line, cut)) : (float64_t)_line_map_row_of(state->map, line);
                    float64_t centred = row - maximum(0.0, ((float64_t)viewport.y / (float64_t)frame->row_points - 1.0) * 0.5);
                    float64_t wanted = centred * (float64_t)frame->row_points + (float64_t)_code_find_room(*frame) - place.scroll_base; // the container's points less the base, which is what the span is in
                    float64_t settled = wanted < 0.0 ? 0.0 : (wanted > place.scroll_span ? place.scroll_span : wanted);
                    state->minimap_grab = y - (float32_t)((float64_t)place.travel * settled / place.scroll_span);
                }
            }
            float64_t ratio = place.travel > 0.0f ? (float64_t)(y - state->minimap_grab) / (float64_t)place.travel : 0.0;
            ratio = ratio < 0.0 ? 0.0 : (ratio > 1.0 ? 1.0 : ratio);
            // Live, not through `write_state`'s snapshot: the offset is the container's position and
            // the solve reads it at `end`, so a deferred write would land after the rows were placed.
            _code_set_scroll(frame, {at.x, ratio * place.scroll_span + place.scroll_base - (float64_t)_code_find_room(*frame)});
        }

        // A line's text swept byte to column, tabs expanded and each grapheme its cells on the grid (a CJK
        // character or an emoji two, a control none) - `text::grapheme_cells`, the grid's rule with no font, since the
        // strip lays nothing out; it counts a sequence the font draws as its pieces as the one grapheme it is. A token is
        // a **byte** range and the strip is drawn in columns, and the difference is the part of a
        // minimap a person actually reads: a leading tab is one byte and four columns, and an
        // indent drawn one byte wide is a picture of nothing.
        //
        // It is a **cursor carried across the line's tokens**, not a function of an offset. The
        // tokens are sorted and do not overlap, so one walk answers all of them; asked afresh per
        // offset it re-walks the line's whole prefix twice a token, which is quadratic in the line
        // and was a third of the strip's cost when measured (`--benchmark`, 0.17 ms against 0.13).
        struct _minimap_sweep_t
        {
            string_t text;
            uint32_t tab_width;
            uint32_t at, column;
        };

        static uint32_t _minimap_column_to(_minimap_sweep_t *sweep, uint32_t offset)
        {
            while (sweep->at < offset && sweep->at < sweep->text.length)
            {
                if (sweep->text.data[sweep->at] == '\t')
                {
                    sweep->column += sweep->tab_width - (sweep->column % sweep->tab_width);
                    sweep->at++;
                    continue;
                }
                uint32_t next = sweep->at;
                sweep->column += pyco::text::grapheme_cells(sweep->text, sweep->at, &next);
                sweep->at = next;
            }
            return sweep->column;
        }

        // The tokens that reach [from, to) of a line's bytes, cut to it and moved to its start, into the
        // frame's arena: a cut row's share of its line's, found by a search, never a walk from the
        // line's first token.
        static uint32_t _minimap_slice(const pyco::text::token_t *tokens, uint32_t count, uint32_t from, uint32_t to, const pyco::text::token_t **out)
        {
            *out = nullptr;
            if (!tokens || !count)
            {
                return 0;
            }
            uint32_t low = 0;
            uint32_t high = count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (tokens[middle].byte_end <= from)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            uint32_t reach = low;
            while (reach < count && tokens[reach].byte_begin < to)
            {
                reach++;
            }
            if (reach == low)
            {
                return 0;
            }
            pyco::text::token_t *sliced = allocate_array<pyco::text::token_t>(_code_scratch(), reach - low);
            if (!sliced)
            {
                set_error("ui: the room for a minimap row's %u token(s) was refused: it is drawn plain this frame", reach - low);
                return 0;
            }
            for (uint32_t index = low; index < reach; index++)
            {
                pyco::text::token_t token = tokens[index];
                token.byte_begin = token.byte_begin > from ? token.byte_begin - from : 0;
                token.byte_end = minimum(token.byte_end, to) - from;
                sliced[index - low] = token;
            }
            *out = sliced;
            return reach - low;
        }

        // What the strip shows besides the code, gathered **once** into one array sorted by key - the
        // line on the strip, the row on the track (`_code_mark_rows_t`): what is gathered over is
        // bounded, so the array is, and both the sources and the draw walk keys in increasing order -
        // so an insert is a binary search and a lookup is a cursor.
        //
        // Two invariants make that hold, and each of them was a way to spend a frame. A mark is
        // made **only for a key there is a slot for** - on the strip a line inside the window *and*
        // not folded away - so the array is bounded by the strip's capacity or the track's rows
        // however much a source has to say; and every source is entered where the window is rather
        // than walked from its start, which is the rule `_code_match_first_at` already exists for.
        //
        // They are marks rather than washes for everything but the selection, because a strip a
        // hundred points wide has room for columns and a wash over a line the size of a find match
        // says "this whole line" about three characters. The columns are the gutter's idea said in
        // miniature: changes lead, find and diagnostics trail.
        struct _minimap_mark_t
        {
            uint32_t key;   // the line on the strip, the row on the track
            paint_t change; // the line's change bar, unset for none
            color_t find;
            paint_t range;                   // an app's range style's `mark`: the later source's on a line two sources mark
            pyco::text::severity_t severity; // the **worst** on the line, which is the rule the gutter's own mark follows
            bool diagnostic;                 // ... and whether there is one at all, since no severity value means "none"
            bool selected;
            float32_t y; // filled in by the line walk: where the line it is about landed
            bool placed; //
        };

        // Is this line one the strip draws? Inside the window and not folded away - the second
        // half is what keeps a fold inside the window from filling the array with marks for lines
        // that have nowhere to be drawn.
        static bool _minimap_shows(const _code_frame_t &frame, const _minimap_place_t &place, uint32_t line)
        {
            return line >= place.first && line <= place.last && _line_map_rows(frame.state->map, line) != 0;
        }

        // **Where the marks are kept**, which is the one thing the strip and the track differ in: the strip keeps a mark
        // a line its window shows, and the track - the core's vertical scrollbar, while no strip is on the screen - a
        // mark a row of its own over the whole document, each line at its place along the scroll. One gathering serves
        // both, so the two pictures of one file never disagree about what is in it. A source is **entered again past
        // every row it marks**, by its own search: the cost is the rows times the sources, never what a source holds -
        // a file of a million matches costs the track no more than its height.
        struct _code_mark_rows_t
        {
            uint32_t first, last;          // the lines gathered over
            const _minimap_place_t *place; // the strip's window; null for the track
            float64_t room;                // the track's: find's room above line 1, points
            float64_t content;             // ... the content the core's thumb is a ratio of, points: past the viewport, since the track shows
            uint32_t rows;                 // ... and its rows, the marks it holds
        };

        // A line's key: the strip's line itself, the track's row - where the line's first row is along the content, a
        // hidden line at the last row of the line its fold stands on.
        static uint32_t _code_mark_key(const _code_frame_t &frame, const _code_mark_rows_t &rows, uint32_t line)
        {
            if (rows.place)
            {
                return line;
            }
            const _line_map_t &map = frame.state->map;
            uint32_t row = _line_map_row_of(map, line);
            row = !_line_map_rows(map, line) && row ? row - 1 : row;
            float64_t y = rows.room + (float64_t)row * (float64_t)frame.row_points;
            int64_t key = 0;
            float_to_integer(floor(y / rows.content * (float64_t)rows.rows), 0, (int64_t)rows.rows - 1, &key);
            return (uint32_t)key;
        }

        // Does a line get a mark: on the strip, one it shows; on the track, any line of the document - a hidden one's
        // stands on its fold, which is where a person unfolds to see it.
        static bool _code_mark_takes(const _code_frame_t &frame, const _code_mark_rows_t &rows, uint32_t line)
        {
            return rows.place ? _minimap_shows(frame, *rows.place, line) : line < frame.line_count;
        }

        // The first line past `line` that a mark of its own can stand on: on the strip the next line shown, a fold
        // skipped in one lookup; on the track the first line of the next row, so a row is visited once however many lines
        // fold into it. Always past `line`; the line count when there is none.
        static uint32_t _code_mark_after(const _code_frame_t &frame, const _code_mark_rows_t &rows, uint32_t line)
        {
            const _line_map_t &map = frame.state->map;
            if (rows.place)
            {
                return _minimap_next(map, line, frame.line_count);
            }
            uint32_t key = _code_mark_key(frame, rows, line);
            if (key + 1 >= rows.rows || !map.total_rows)
            {
                return frame.line_count;
            }
            // The first map row at or past the next row's top, and the first line that begins there: a line whose first
            // row is above it is this row's, and the hidden lines after it are on its last row.
            float64_t top = ((float64_t)(key + 1) * rows.content / (float64_t)rows.rows - rows.room) / (float64_t)frame.row_points;
            int64_t row = 0;
            float_to_integer(ceil(top), 0, (int64_t)map.total_rows, &row);
            if ((uint32_t)row >= map.total_rows)
            {
                return frame.line_count;
            }
            uint32_t within = 0;
            uint32_t next = _line_map_line_at(map, (uint32_t)row, &within);
            next = within ? next + 1 : next;
            return next > line ? minimum(next, frame.line_count) : line + 1;
        }

        // The mark for a key, made if there is none. The array stays sorted, which is what the
        // draw's cursor and every insert after this one depend on. The pointer is good until the
        // **next** call, which may grow the array: every caller below writes through it and lets
        // it go on the same key.
        static _minimap_mark_t *_minimap_mark(list_t<_minimap_mark_t> *marks, uint32_t key)
        {
            uint32_t low = 0;
            uint32_t high = marks->length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (marks->data[middle].key < key)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            if (low < marks->length && marks->data[low].key == key)
            {
                return &marks->data[low];
            }
            _minimap_mark_t blank = {};
            blank.key = key;
            // Within the room had before the marks were gathered: one mark a key, every key marked - past
            // it is a bug, stopped in every build, never a mark lost or a write past it.
            return &list_insert_reserved(marks, low, blank);
        }

        // Bytes no token covers, in the text paint, as a row draws them: a block per run of
        // non-whitespace in [from, to) - a whole line with no tokens yet, the gaps a lexer leaves
        // between its tokens, a plain document's every line, a long line's bytes past the token
        // bound. The sweep is the colored pass's own and moves forward with it, so a tab is as many
        // columns here as it is there. false once the strip's width is passed.
        static bool _minimap_plain(render_buffer_t buffer, _minimap_sweep_t *sweep, const _code_frame_t &frame, const _minimap_place_t &place, uint32_t from, uint32_t to, float32_t y, float32_t height)
        {
            style_t style = {};
            style.fill = frame.text_paint;
            uint32_t at = from;
            to = minimum(to, sweep->text.length);
            while (at < to)
            {
                char byte = sweep->text.data[at];
                if (byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n')
                {
                    at++;
                    continue;
                }
                uint32_t run = at;
                while (run < to && sweep->text.data[run] != ' ' && sweep->text.data[run] != '\t' && sweep->text.data[run] != '\r' && sweep->text.data[run] != '\n')
                {
                    run++;
                }
                uint32_t begin = _minimap_column_to(sweep, at);
                uint32_t end = _minimap_column_to(sweep, run);
                float32_t x = (float32_t)begin * frame.minimap_column;
                if (x >= place.strip.width)
                {
                    return false; // the rest of the line is off the strip
                }
                if (end > begin)
                {
                    add_rect(buffer, {x, y, minimum((float32_t)(end - begin) * frame.minimap_column, place.strip.width - x), height}, style);
                }
                at = run;
            }
            return true;
        }

        static void _code_marks(_code_frame_t *frame, const _code_mark_rows_t &rows, list_t<_minimap_mark_t> *marks)
        {
            const theme_t &tokens = *frame->tokens;
            const code_document_t &document = *frame->document;
            const pyco::text::buffer_t &buffer = document.editor.buffer;
            const _line_map_t &map = frame->state->map;
            uint32_t line_count = frame->line_count;
            if (!line_count || rows.first > rows.last)
            {
                return;
            }

            // The app's changes, by the gutter's own rule: each listed source's ranges that reach the
            // lines gathered over, found by a search and placed through their version's bridge, every line
            // a range covers marked - and on a line two cover, the first source listed wins, so the
            // sources are walked in order and a line once marked is kept. Entered again past each range
            // it marks, so a source of a million ranges costs the rows they fall in.
            for (uint32_t source = 0; source < frame->options.change_source_count; source++)
            {
                uint32_t from_line = rows.first;
                while (from_line <= rows.last)
                {
                    _code_change_walk_t walk = {};
                    _code_change_place_t change = {};
                    if (!_code_changes_begin(document, frame->options.change_sources[source], from_line, rows.last, &walk))
                    {
                        break;
                    }
                    uint32_t past = from_line; // where the walk is entered next: past the rows the range it marks stands on
                    while (past == from_line && _code_changes_next(document, &walk, &change))
                    {
                        paint_t paint = _code_change_paint(tokens, change);
                        if (paint.kind == paint_kind_t::unset)
                        {
                            continue;
                        }
                        uint32_t line = maximum(change.first_line, from_line);
                        uint32_t stop = minimum(change.last_line, rows.last);
                        for (; line <= stop && line < line_count; line = _code_mark_after(*frame, rows, line))
                        {
                            if (!_code_mark_takes(*frame, rows, line))
                            {
                                continue;
                            }
                            _minimap_mark_t *mark = _minimap_mark(marks, _code_mark_key(*frame, rows, line));
                            mark->change = mark->change.kind != paint_kind_t::unset ? mark->change : paint;
                        }
                        past = maximum(line, from_line + 1);
                    }
                    if (past == from_line)
                    {
                        break; // the source has nothing more here
                    }
                    from_line = past;
                }
            }

            // The find strip's matches - the list it already keeps mapped through the journal, so
            // the marks say where they are in the *whole* file, which is the one thing the lit
            // matches in the text cannot say. **Entered at the lines gathered over, and again past
            // each row marked**, never walked from the start: a file full of one word keeps a hundred
            // thousand matches, and marks that read all of them every frame would cost the file's size
            // rather than the strip's or the track's.
            const code_find_t &find = frame->view->find;
            const _code_find_walk_t &walk = *frame->state->find_walk;
            if (find.open && find.query[0])
            {
                int32_t index = _code_match_first_at(walk.matches, pyco::text::buffer_line_offset(buffer, rows.first));
                while (index >= 0 && (uint32_t)index < walk.matches.length)
                {
                    uint32_t line = pyco::text::buffer_line_of(buffer, walk.matches.data[index].begin);
                    if (line > rows.last)
                    {
                        break; // the list is sorted by offset, so it is sorted by line
                    }
                    if (_code_mark_takes(*frame, rows, line))
                    {
                        _minimap_mark_t *mark = _minimap_mark(marks, _code_mark_key(*frame, rows, line));
                        mark->find = mark->find.a > 0.0f ? mark->find : tokens.editor.find_match;
                    }
                    uint32_t next = _code_mark_after(*frame, rows, line);
                    if (next >= line_count || next > rows.last)
                    {
                        break;
                    }
                    index = _code_match_first_at(walk.matches, pyco::text::buffer_line_offset(buffer, next));
                }
            }

            // The app's range styles that ask for a mark (`code_range_style_t::mark`) - a results page's matches - by the find
            // marks' own rule: each source **entered at the lines gathered over** by its search, and again past each range it
            // marks, never walked from its start. In the order the view lists the sources, so the later one's mark is the
            // line's, as `foreground` is; of one source's ranges on a line, the first's.
            if (frame->options.style_source_count)
            {
                uint32_t window_end = rows.last + 1 < line_count ? pyco::text::buffer_line_offset(buffer, rows.last + 1) : pyco::text::buffer_length(buffer);
                for (uint32_t source = 0; source < frame->options.style_source_count; source++)
                {
                    uint32_t from_line = rows.first;
                    while (from_line <= rows.last)
                    {
                        _code_style_walk_t styles = {};
                        if (!_code_styles_begin(document, frame->options.style_sources[source], pyco::text::buffer_line_offset(buffer, from_line), window_end, &styles))
                        {
                            break;
                        }
                        uint32_t past = from_line;
                        uint32_t from = 0;
                        uint32_t to = 0;
                        const code_range_style_t *style = nullptr;
                        while (past == from_line && _code_styles_next(document, &styles, &from, &to, &style))
                        {
                            if (style->mark.kind == paint_kind_t::unset || from >= window_end)
                            {
                                continue;
                            }
                            uint32_t line = maximum(pyco::text::buffer_line_of(buffer, from), from_line);
                            uint32_t stop = minimum(pyco::text::buffer_line_of(buffer, to > from ? to - 1 : from), rows.last);
                            for (; line <= stop && line < line_count; line = _code_mark_after(*frame, rows, line))
                            {
                                if (!_code_mark_takes(*frame, rows, line))
                                {
                                    continue;
                                }
                                _minimap_mark(marks, _code_mark_key(*frame, rows, line))->range = style->mark; // never twice by one source: it is entered again past the row
                            }
                            past = maximum(line, from_line + 1);
                        }
                        if (past == from_line)
                        {
                            break;
                        }
                        from_line = past;
                    }
                }
            }

            // The provider's diagnostics, in the document's current coordinates: their line is
            // already what it is *now*, which is the whole point of the document placing them.
            // Every line one covers, and the **worst** severity on each, which is the rule
            // `code_line_diagnostic` states for the gutter - a strip that said warning where the
            // gutter said error would be two pictures of one fact disagreeing.
            if (frame->diagnostics)
            {
                const pyco::text::diagnostic_t *published = nullptr;
                uint32_t count = code_document_diagnostics(document, &published);
                for (uint32_t index = 0; index < count; index++)
                {
                    uint32_t first = 0;
                    uint32_t last = 0;
                    _code_diagnostic_lines(buffer, published[index].begin, published[index].end, &first, &last);
                    uint32_t line = maximum(first, rows.first);
                    uint32_t stop = minimum(last, rows.last);
                    for (; line <= stop && line < line_count; line = _code_mark_after(*frame, rows, line))
                    {
                        if (!_code_mark_takes(*frame, rows, line))
                        {
                            continue;
                        }
                        _minimap_mark_t *mark = _minimap_mark(marks, _code_mark_key(*frame, rows, line));
                        mark->severity = mark->diagnostic ? (pyco::text::severity_t)minimum((uint32_t)mark->severity, (uint32_t)published[index].severity) : published[index].severity;
                        mark->diagnostic = true;
                    }
                }
            }

            // **Where the person is**, which on a strip is one idea and not two: the lines a
            // selection covers, *and* the line each caret sits on with nothing selected. A bare
            // caret marked nothing at all, so a file being edited at three places looked idle
            // - and the view's own current-line wash is no answer here, both
            // because it is four percent of white and would not survive a line two points tall,
            // and because it is drawn for one caret with no selection, which is exactly the case a
            // strip has least need to locate.
            //
            // Whole lines, in the selection's own color. A three-character selection drawn to
            // scale on a strip a point a character wide is a mark nobody sees, and what the strip
            // is for is *where in the file*. **The strip's alone**: on the track the core's thumb
            // already says where the person is, and a wash under it would say it twice.
            if (!rows.place)
            {
                return;
            }
            uint32_t carets = pyco::text::editor_caret_count(document.editor, frame->view->carets);
            for (uint32_t index = 0; index < carets; index++)
            {
                pyco::text::caret_t caret = pyco::text::editor_caret(document.editor, frame->view->carets, index);
                uint32_t begin = pyco::text::buffer_line_of(buffer, minimum(caret.anchor, caret.head));
                uint32_t end = pyco::text::buffer_line_of(buffer, maximum(caret.anchor, caret.head));
                uint32_t line = maximum(begin, rows.first);
                uint32_t stop = minimum(end, rows.last);
                // A selection that runs across a fold is the reason this steps rows too: the lines
                // between its ends are the document's, and a fold hiding fifty thousand of them
                // inside the window is fifty thousand marks for lines with nowhere to be drawn.
                line = _line_map_rows(map, line) ? line : _minimap_next(map, line, line_count);
                for (; line <= stop && line < line_count; line = _code_mark_after(*frame, rows, line))
                {
                    _minimap_mark(marks, _code_mark_key(*frame, rows, line))->selected = true;
                }
            }
        }

        void _minimap_declare(_code_frame_t *frame, builder_t builder, const _minimap_place_t &place)
        {
            if (!place.present)
            {
                return;
            }
            const theme_t &tokens = *frame->tokens;
            // The strip's ground is a shade off the code's own, so the picture reads as a margin of
            // the file rather than as a second surface: a strip painted out of the palette lands on
            // whatever token a preset happens to have near it.
            color_t ground = tokens.editor.background.a > 0.0f ? tokens.editor.background : tokens.background;
            color_t selection = _selection_color(builder, frame->focused); // the marks of where the person is take the view's own selection paint
            box_t strip = {};
            strip.id = "minimap";
            strip.width = fixed(place.strip.width);
            strip.height = fixed(place.strip.height);
            strip.position = position_t::absolute;
            strip.offset = {place.strip.x, place.strip.y};
            strip.overflow = overflow_t::clip; // a line longer than the strip runs out, as it does in every minimap
            // The ground is always painted and `opacity` fades **the whole strip** uniformly - the
            // ground, the blocks, the marks and the box together - which is what semi-transparent
            // means: a panel you can see through, not a transparent panel with solid things on it.
            // Fading only what is drawn *in* it leaves the ground fully clear and the blocks fully
            // solid, which reads as neither one thing nor the other.
            strip.style.fill = solid(ground);
            strip.style.opacity = points(frame->minimap_opacity);
            strip.source = frame->options.source;
            // An **item**, because the strip is a control: a press on it scrolls the view. Its
            // result is read at the top of the next frame (`_minimap_press`) rather than here,
            // where it would be a frame late - the same door the gutter's zones go through.
            // `no_blur`, because a press on it must leave the keyboard in the view it scrolls, and
            // the strip itself is not focusable; `drag`, so a gesture that leaves the strip's own
            // edge keeps tracking; and the arrow, since the innermost item's cursor wins and the
            // view's is the I-beam.
            item_options_t taken = {};
            taken.drag = true;
            taken.no_blur = true;
            taken.no_focus_ring = true;
            taken.cursor = application::cursor_t::arrow;
            element_t element = ui::item(builder, strip, taken, strip.source).element;
            render_buffer_t buffer = element_render(builder, element);

            float32_t line_height = frame->minimap_line;
            float32_t mark_height = maximum(line_height - (line_height > 1.5f ? 1.0f : 0.0f), 1.0f / maximum(frame->scale, 0.001f));
            uint32_t tab_width = frame->style.tab_width > 0.0f ? (uint32_t)frame->style.tab_width : 4; // the shaper's own, so a tab is as wide here as it is in the text
            list_t<_minimap_mark_t> marks = {};
            list_init(&marks, _code_scratch());
            // A mark a line the strip shows, and no more: their room is had first, so no insert is refused.
            if (list_reserve(&marks, place.last - place.first + 1))
            {
                _code_mark_rows_t rows = {};
                rows.first = place.first;
                rows.last = place.last;
                rows.place = &place;
                _code_marks(frame, rows, &marks);
            }
            else
            {
                set_error("ui: the room for the minimap's marks of %u line(s) was refused: they are not drawn this frame", place.last - place.first + 1);
            }
            float32_t column = maximum(CODE_MINIMAP_COLUMN * 2.0f, place.strip.width * CODE_MINIMAP_MARK_FRACTION); // the mark columns either side of the code
            // The marks are sorted by line and so is this walk, so the two advance together: a
            // cursor, not a search. Searched per line it is quadratic in the window, and the
            // window is five hundred lines on a view the height of a screen.
            uint32_t at_mark = 0;
            uint32_t drawn = 0;
            uint32_t line = place.first;
            uint32_t cut = place.first_row;
            if (line < frame->line_count && !_line_map_rows(frame->state->map, line))
            {
                line = _minimap_next(frame->state->map, line, frame->line_count); // folded away: no rows, no place on the strip
                cut = 0;
            }
            for (bool more = line < frame->line_count; more && drawn < place.count; more = _minimap_step(*frame, &line, &cut))
            {
                float32_t y = place.offset + (float32_t)drawn * line_height; // from the window's cut top: whole lines down from a device pixel
                drawn++;
                while (at_mark < marks.length && marks.data[at_mark].key < line)
                {
                    at_mark++;
                }
                _minimap_mark_t *mark = at_mark < marks.length && marks.data[at_mark].key == line ? &marks.data[at_mark] : nullptr;
                if (mark)
                {
                    // A line's marks stand beside its first row on the strip; a selection washes
                    // every row of it.
                    if (!mark->placed)
                    {
                        mark->y = y;
                        mark->placed = true;
                    }
                    // The selection is a **wash under** the code: it is a background, and the
                    // lines it is about have to stay readable through it. The two mark columns go
                    // over the code instead, in the pass below - drawn here they would be painted
                    // over by the very blocks they stand beside, which is what the first cut did.
                    if (mark->selected)
                    {
                        style_t wash = {};
                        wash.fill = solid(selection);
                        add_rect(buffer, {0.0f, y, place.strip.width, mark_height}, wash);
                    }
                }
                const pyco::text::token_t *line_tokens = nullptr;
                uint32_t token_count = 0;
                bool colored = false;
                string_t text = {};
                uint32_t line_begin = 0;
                if (_minimap_rows(*frame, line) > 1)
                {
                    // **A byte-row of a cut line, read only as far as the strip's columns reach**: a
                    // column is a code point at least, four bytes at most. Colored from the tokens
                    // the view's rows of the line were cut from, where it has drawn one this version,
                    // else drawn plain - the strip never tokenises a long line itself.
                    _code_row_t piece = _code_row(frame->document->editor.buffer, line, cut, frame->state->row_starts);
                    int64_t whole_columns = 0;
                    float_to_integer(place.strip.width / maximum(frame->minimap_column, 0.001f), 0, (int64_t)UINT32_MAX - 1, &whole_columns); // the cast's range: the line's end bounds the sample
                    uint32_t columns = (uint32_t)whole_columns + 1;
                    uint32_t sample_end = (uint32_t)minimum((uint64_t)piece.text_end, (uint64_t)piece.begin + (uint64_t)columns * 4);
                    text = pyco::text::buffer_text(frame->document->editor.buffer, piece.begin, sample_end, _code_scratch());
                    line_begin = piece.begin;
                    uint32_t long_count = 0;
                    const pyco::text::token_t *long_tokens = pyco::text::cached_long_line_tokens(*frame->state->lines, line, frame->document->editor.buffer.version, &long_count);
                    colored = long_tokens != nullptr;
                    token_count = _minimap_slice(long_tokens, long_count, piece.begin - piece.line_begin, sample_end - piece.line_begin, &line_tokens);
                }
                else
                {
                    colored = _code_line_tokens(frame, line, &line_tokens, &token_count);
                    text = pyco::text::buffer_line(frame->document->editor.buffer, line, _code_scratch());
                    line_begin = pyco::text::buffer_line_offset(frame->document->editor.buffer, line);
                }
                if (!text.data)
                {
                    continue; // the read was refused, and said: the line is drawn next frame
                }
                _minimap_sweep_t sweep = {text, tab_width, 0, 0};
                // The provider's layers over the lexer, as the row merges them - and over nothing
                // where the lexer has not reached, since a layer does not wait for the frontier.
                token_count = _code_line_colors(frame, line_begin, line_begin + text.length, line_tokens, colored ? token_count : 0, 0, 0, text.length, &line_tokens);
                if (!colored)
                {
                    // Past the highlighter's frontier: **drawn plain, exactly as a row is** - one
                    // block per run of non-whitespace, in the text paint, and asked for again next
                    // frame. Drawn as nothing instead the strip goes blank beside code the view is
                    // showing, which is precisely when a person is looking at it: a jump to the
                    // middle of a large file takes several budgeted frames for the chain to reach,
                    // and what the strip is for - the shape of the file, its indents, how long its
                    // lines are - needs no color at all. A layer's spans go over it.
                    _minimap_plain(buffer, &sweep, *frame, place, 0, text.length, y, mark_height);
                    if (!token_count)
                    {
                        continue;
                    }
                    sweep = {text, tab_width, 0, 0}; // the spans sweep the line again, from its start
                }
                // The tokens in their colors and **the bytes between them in the text's own**, as
                // the row draws them: a lexer leaves bytes it has no kind for, a plain document's
                // lexer leaves all of them, and a long line's tokens stop at the token bound. Only
                // over a colored line - one drawn plain above is whole already, and the spans
                // here are a layer's over it.
                uint32_t painted = 0; // the bytes before this are drawn, or are a token's
                bool within = true;   // ... and the strip's width not yet passed
                for (uint32_t index = 0; index < token_count; index++)
                {
                    const pyco::text::token_t &token = line_tokens[index];
                    if (colored && token.byte_begin > painted && !_minimap_plain(buffer, &sweep, *frame, place, painted, token.byte_begin, y, mark_height))
                    {
                        within = false;
                        break;
                    }
                    painted = maximum(painted, token.byte_end);
                    if (token.byte_end <= token.byte_begin)
                    {
                        continue;
                    }
                    color_t color = _code_token_color(tokens, token.kind);
                    if (color.a <= 0.0f)
                    {
                        color = frame->text_paint.color;
                    }
                    uint32_t begin = _minimap_column_to(&sweep, token.byte_begin);
                    uint32_t end = _minimap_column_to(&sweep, token.byte_end);
                    if (end <= begin)
                    {
                        continue; // whitespace expands to columns but paints none of them
                    }
                    float32_t x = (float32_t)begin * frame->minimap_column;
                    float32_t width = (float32_t)(end - begin) * frame->minimap_column;
                    if (x >= place.strip.width)
                    {
                        within = false;
                        break; // the rest of the line is off the strip, and the tokens are in order
                    }
                    style_t style = {};
                    style.fill = solid(color);
                    add_rect(buffer, {x, y, minimum(width, place.strip.width - x), mark_height}, style);
                }
                if (colored && within && painted < text.length)
                {
                    _minimap_plain(buffer, &sweep, *frame, place, painted, text.length, y, mark_height);
                }
            }
            // The mark columns, over the code: the gutter's idea in miniature - changes lead,
            // diagnostics and find matches trail - so a line's marks stand beside its shape rather
            // than inside it, and the code never hides them.
            for (uint32_t index = 0; index < marks.length; index++)
            {
                const _minimap_mark_t &mark = marks.data[index];
                if (!mark.placed)
                {
                    continue; // its line fell outside what the strip had room for
                }
                if (mark.change.kind != paint_kind_t::unset)
                {
                    style_t band = {};
                    band.fill = mark.change;
                    add_rect(buffer, {0.0f, mark.y, column, mark_height}, band);
                }
                color_t trailing = mark.diagnostic ? _code_severity_color(tokens, mark.severity) : mark.find;
                if (trailing.a > 0.0f)
                {
                    style_t band = {};
                    band.fill = solid(trailing);
                    add_rect(buffer, {place.strip.width - column, mark.y, column, mark_height}, band);
                }
                else if (mark.range.kind != paint_kind_t::unset)
                {
                    style_t band = {};
                    band.fill = mark.range; // an app's range: under a diagnostic's mark and the view's own find
                    add_rect(buffer, {place.strip.width - column, mark.y, column, mark_height}, band);
                }
            }
            // The viewport's box **last**, over everything: the strip is a picture of the file and
            // the box is where the person is in it, so nothing on the strip may be drawn on top of
            // it. Washed rather than filled - a solid one would hide the very lines it points at -
            // and drawn *under* the blocks it would be interrupted wherever a line is dense, which
            // reads as a ragged edge rather than as a rectangle.
            if (!frame->options.minimap.no_slider && place.box_height > 0.0f && place.travel > 0.0f)
            {
                color_t box = tokens.text_muted; // the core's own thumb recipe: `text_muted` faded
                box.a *= CODE_MINIMAP_BOX_ALPHA;
                style_t wash = {};
                wash.fill = solid(box);
                // **On device pixels, its top and its height each**, as the rows under it are: drawn at a
                // fraction its edges are soft and sharpen and soften as it glides, and its top sits half a pixel off the
                // row it is over. Snapped here alone - `box_y` stays the ratio's exact place, which the press and the grab
                // solve against.
                float32_t pixels = maximum(frame->scale, 0.001f);
                float32_t box_top = floorf(place.box_y * pixels + 0.5f) / pixels;
                float32_t box_height = maximum(floorf(place.box_height * pixels + 0.5f), 1.0f) / pixels;
                add_rect(buffer, {0.0f, box_top, place.strip.width, box_height}, wash);
            }
        }

        // **The scrollbar's column is opaque** ("text does run behind scrollbar, i can see it").
        // The view reserves the column - the text wraps short of it - but an unwrapped long line, a selection, a line's
        // wash and a find match run on under it wherever no reserved strip clips the rows, and the core's track is drawn
        // over the container with no ground of its own, so letters showed through the thumb and between the marks. One box
        // of the editor's own ground at full alpha, declared after everything the view draws there and before the marks,
        // with the core's thumb drawn after the subtree, over it: strip or no strip, thumb or no thumb, nothing is seen in
        // the column but the track. Nothing is lost under it: the content is as wide as the text plus the column and the
        // strip (`code_editor`'s `occluded`), so full sideways scroll brings a line's last glyph clear of it. One box, not
        // a clip on each thing that draws there - the rows, the selection, the washes, the sections - which would be a
        // rule in every one of them.
        void _code_scrollbar_ground_declare(_code_frame_t *frame, builder_t builder, const viewport_t &viewport)
        {
            float32_t bar = frame->scrollbar_points;
            if (bar <= 0.0f || viewport.size.y <= 0.0f)
            {
                return; // no column: a theme with no tracks
            }
            const theme_t &tokens = *frame->tokens;
            color_t ground = tokens.editor.background.a > 0.0f ? tokens.editor.background : tokens.background; // the view's own body's, and the strip's
            ground.a = 1.0f;
            box_t column = {};
            column.id = "scrollbar ground";
            column.width = fixed(bar);
            column.height = fixed(viewport.size.y);
            column.position = position_t::absolute;
            column.offset = {(float32_t)viewport.size.x - bar, 0.0f};
            column.style.fill = solid(ground);
            column.source = frame->options.source;
            ui::box(builder, column);
        }

        // **The minimap's marks on the core's vertical track**, strip or no strip: a strip pictures a window of a
        // long file, so a change or a diagnostic past it was seen nowhere; the track holds the whole file at a glance. The
        // same gathering as the strip's, over the whole document, a key a row of the track: each
        // line at its place along the content the core's thumb is a ratio of, so a line's mark is beside the thumb when
        // the line is at the view's top. A plain box and not an item, at the track's own place - the room the view
        // reserves for it whether or not a thumb shows - so a press, a page and a grab on the track are the core's as they
        // were, and the thumb is drawn over the marks (the core emits a container's thumbs after its subtree). A change
        // in the track's leading half; a diagnostic, a find match or a range's mark in its trailing half, by the strip's
        // own precedence, over the column's ground. Nothing is declared when nothing is marked. The cost is the track's
        // rows, not the document's lines: each source is entered by a search at a row and left past it.
        void _code_track_declare(_code_frame_t *frame, builder_t builder, const viewport_t &viewport)
        {
            float32_t bar = frame->scrollbar_points;
            if (bar <= 0.0f || !frame->line_count || viewport.size.y <= 0.0f)
            {
                return; // there is no track
            }
            // **Only where the view scrolls**, by the solver's own test for the track: a view whose text fits - a code field,
            // a short file with no page past its end - shows all of it, marks and all, and a column of marks beside it in
            // a room no thumb stands in would say again what is on the screen.
            float64_t content = _code_content_height(*frame, viewport.size.y);
            if (!scroll_track_shows((float32_t)content, viewport.size.y))
            {
                return;
            }
            float32_t pixels = maximum(frame->scale, 0.001f);
            float32_t mark = maximum(floorf(CODE_TRACK_MARK * pixels + 1.0e-3f), 1.0f) / pixels; // whole device pixels, at least one
            int64_t count = 0;
            float_to_integer(floorf(viewport.size.y / mark), 0, (int64_t)UINT32_MAX, &count);
            if (count < 1)
            {
                return;
            }
            _code_mark_rows_t rows = {};
            rows.first = 0;
            rows.last = frame->line_count - 1;
            rows.room = (float64_t)_code_find_room(*frame);
            rows.content = content; // past the viewport: the track shows
            rows.rows = (uint32_t)count;
            list_t<_minimap_mark_t> marks = {};
            list_init(&marks, _code_scratch());
            // A mark a row at most, and no more: their room is had first, so no insert is refused.
            if (!list_reserve(&marks, rows.rows))
            {
                set_error("ui: the room for the scrollbar's marks of %u row(s) was refused: they are not drawn this frame", rows.rows);
                return;
            }
            _code_marks(frame, rows, &marks);
            if (!marks.length)
            {
                return;
            }
            box_t track = {};
            track.id = "track marks";
            track.width = fixed(bar);
            track.height = fixed(viewport.size.y);
            track.position = position_t::absolute;
            track.offset = {(float32_t)viewport.size.x - bar, 0.0f};
            track.source = frame->options.source;
            render_buffer_t buffer = element_render(builder, ui::box(builder, track));
            const theme_t &tokens = *frame->tokens;
            float32_t half = bar * 0.5f;
            for (uint32_t index = 0; index < marks.length; index++)
            {
                const _minimap_mark_t &at = marks.data[index];
                float32_t y = (float32_t)at.key * mark;
                if (at.change.kind != paint_kind_t::unset)
                {
                    style_t band = {};
                    band.fill = at.change;
                    add_rect(buffer, {0.0f, y, half, mark}, band);
                }
                color_t trailing = at.diagnostic ? _code_severity_color(tokens, at.severity) : at.find;
                style_t band = {};
                band.fill = trailing.a > 0.0f ? solid(trailing) : at.range; // an app's range: under a diagnostic's mark and the view's own find
                if (band.fill.kind != paint_kind_t::unset)
                {
                    add_rect(buffer, {half, y, bar - half, mark}, band);
                }
            }
        }
    } // namespace ui
} // namespace pyco
