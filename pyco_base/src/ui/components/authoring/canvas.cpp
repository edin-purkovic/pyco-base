// canvas.cpp - the canvas. An image under zoom and pan, the checkerboard under
// its alpha, a pixel grid, rulers with guides dragged out of them, a selection, a probe and the
// app's own overlay - built on the public core like every family here, in one `virtual_item`.
//
// The construction ("The construction"), and the reason for each part of it:
//  - **The canvas is one virtual_item**: the item and the scroll container at once, the code
//    editor's view shape. The wheel walk asks each node's item and then its container, deepest
//    first, so a zoom's wheel is the item's claim - gated, with a mouse's notch let through under
//    CANVAS_WHEEL_ZOOM - and every other wheel scrolls the container, whose bars are the core's.
//  - **Everything inside it is declared in the solve**, from the offset the solve settled on and
//    in this order, which is the order it is drawn in and the reverse of the order it is hit: the
//    checkerboard, the image, an overlay box (the pixel grid, the guides, the selection and the
//    app's draw), the rulers and their corner, and a grab item per guide.
//  - **The view is exact and the drawing is on the device grid.** The image's origin is carried
//    from frame to frame in float64 and only the scroll the core applied is added to it, so a
//    zoom about a point, a pan and a resize are each exact whatever the pad around the image does.
//    The image is drawn at that view snapped edge by edge (`_canvas_drawn`), and everything drawn
//    or reported in image space is that one snapped rectangle's mapping.
//  - Results of the items declared inside the solve are read at the top of the next call through
//    `interaction`, the gutter's pattern, so an event reports in the frame its input arrived.

#include "internal.h"
#include <math.h>
#include <string.h>

namespace pyco
{
    namespace ui
    {
        // ---- the ladder --------------------------------------------------------------------------
        // One table spanning the clamp: its ends are CANVAS_MINIMUM_ZOOM and CANVAS_MAXIMUM_ZOOM, so
        // a step reaches every zoom a gesture can.
        static constexpr float32_t _CANVAS_LADDER[] = {1.0f / 64.0f, 1.0f / 32.0f, 1.0f / 16.0f, 1.0f / 12.0f, 1.0f / 8.0f, 1.0f / 6.0f, 1.0f / 4.0f,
                                                       1.0f / 3.0f, 1.0f / 2.0f, 2.0f / 3.0f, 1.0f, 2.0f, 3.0f, 4.0f,
                                                       6.0f, 8.0f, 12.0f, 16.0f, 32.0f, 64.0f};
        static_assert(_CANVAS_LADDER[0] == CANVAS_MINIMUM_ZOOM && _CANVAS_LADDER[PYCO_COUNT_OF(_CANVAS_LADDER) - 1] == CANVAS_MAXIMUM_ZOOM, "the ladder spans the clamp");

        // A zoom this near a rung, relative to it, is on it: a rung reached by arithmetic - a pinch
        // settling at 2.0000002 - would otherwise be stepped to again.
        constexpr float32_t CANVAS_RUNG_TOLERANCE = 1.0e-4f;

        static float32_t _canvas_clamp_zoom(float32_t zoom)
        {
            return zoom > 0.0f ? clamp(zoom, CANVAS_MINIMUM_ZOOM, CANVAS_MAXIMUM_ZOOM) : CANVAS_MINIMUM_ZOOM;
        }

        float32_t _canvas_ladder_step(float32_t zoom, int32_t direction)
        {
            zoom = _canvas_clamp_zoom(zoom);
            uint32_t count = PYCO_COUNT_OF(_CANVAS_LADDER);
            if (direction > 0)
            {
                for (uint32_t rung = 0; rung < count; rung++)
                {
                    if (_CANVAS_LADDER[rung] > zoom * (1.0f + CANVAS_RUNG_TOLERANCE))
                    {
                        return _CANVAS_LADDER[rung];
                    }
                }
                return _CANVAS_LADDER[count - 1];
            }
            if (direction < 0)
            {
                for (uint32_t rung = count; rung > 0;)
                {
                    rung--;
                    if (_CANVAS_LADDER[rung] < zoom * (1.0f - CANVAS_RUNG_TOLERANCE))
                    {
                        return _CANVAS_LADDER[rung];
                    }
                }
                return _CANVAS_LADDER[0];
            }
            return zoom;
        }

        // ---- the mapping -----------------------------------------------------------------------------
        // The drawn image's edges, in the element's points: the exact view snapped onto the device
        // grid edge by edge. float64 throughout, because at 64 a 16 384-pixel image is a million
        // device pixels across and the origin of one scrolled to its far end is that far off.
        struct _canvas_edges_t
        {
            float64_t left, top, right, bottom;
        };

        static _canvas_edges_t _canvas_snap_edges(float64_t origin_x, float64_t origin_y, float64_t unit, uint32_t width, uint32_t height, float32_t scale)
        {
            float64_t pixels = scale > 0.0f ? (float64_t)scale : 1.0;
            _canvas_edges_t edges = {};
            edges.left = floor(origin_x * pixels + 0.5) / pixels;
            edges.top = floor(origin_y * pixels + 0.5) / pixels;
            edges.right = floor((origin_x + (float64_t)width * unit) * pixels + 0.5) / pixels;
            edges.bottom = floor((origin_y + (float64_t)height * unit) * pixels + 0.5) / pixels;
            return edges;
        }

        rectangle_t _canvas_drawn(float64_t origin_x, float64_t origin_y, float64_t unit, uint32_t width, uint32_t height, float32_t scale)
        {
            _canvas_edges_t edges = _canvas_snap_edges(origin_x, origin_y, unit, width, height, scale);
            return {(float32_t)edges.left, (float32_t)edges.top, (float32_t)(edges.right - edges.left), (float32_t)(edges.bottom - edges.top)};
        }

        // The drawn mapping: image pixels to the element's points and back, and to the device row or
        // column a boundary is drawn on.
        struct _canvas_map_t
        {
            _canvas_edges_t edges;
            float64_t unit; // the exact view's points per image pixel: the answer when the drawn image is narrower than a pixel
            uint32_t width, height;
            float32_t scale;
        };

        static _canvas_map_t _canvas_map(const _canvas_frame_t &frame)
        {
            _canvas_map_t map = {};
            map.edges = {frame.left, frame.top, frame.right, frame.bottom};
            map.unit = frame.unit;
            map.width = frame.width;
            map.height = frame.height;
            map.scale = frame.scale > 0.0f ? frame.scale : 1.0f;
            return map;
        }

        // Points per image pixel along one axis of the drawn image. An image drawn narrower than a
        // device pixel has no drawn span to divide, and the exact view's unit is the honest answer.
        static float64_t _canvas_span(float64_t low, float64_t high, uint32_t count, float64_t unit)
        {
            float64_t span = high - low;
            return span > 0.0 && count ? span / (float64_t)count : (unit > 0.0 ? unit : 1.0);
        }

        static float64_t _canvas_map_x(const _canvas_map_t &map, float64_t image_x) { return map.edges.left + image_x * _canvas_span(map.edges.left, map.edges.right, map.width, map.unit); }
        static float64_t _canvas_map_y(const _canvas_map_t &map, float64_t image_y) { return map.edges.top + image_y * _canvas_span(map.edges.top, map.edges.bottom, map.height, map.unit); }
        static float64_t _canvas_unmap_x(const _canvas_map_t &map, float64_t screen_x) { return (screen_x - map.edges.left) / _canvas_span(map.edges.left, map.edges.right, map.width, map.unit); }
        static float64_t _canvas_unmap_y(const _canvas_map_t &map, float64_t screen_y) { return (screen_y - map.edges.top) / _canvas_span(map.edges.top, map.edges.bottom, map.height, map.unit); }

        // **The device column an image x is drawn at: the first whose centre is at or past it**, in
        // points. A nearest sampler gives a pixel the texel under its centre, so that column is
        // exactly where the drawn pixels change - which is where a grid line, a guide on a whole
        // pixel and a selection's edge have to stand, or they cut a drawn pixel in two.
        static float64_t _canvas_column(const _canvas_map_t &map, float64_t image_x)
        {
            float64_t pixels = (float64_t)map.scale;
            return ceil(_canvas_map_x(map, image_x) * pixels - 0.5) / pixels;
        }

        static float64_t _canvas_row(const _canvas_map_t &map, float64_t image_y)
        {
            float64_t pixels = (float64_t)map.scale;
            return ceil(_canvas_map_y(map, image_y) * pixels - 0.5) / pixels;
        }

        // ---- the value -----------------------------------------------------------------------------

        void canvas_free(canvas_t *canvas)
        {
            if (canvas)
            {
                list_free(&canvas->guides);
            }
        }

        void canvas_fit(canvas_t *canvas)
        {
            if (canvas)
            {
                canvas->_fit = true;
            }
        }

        void canvas_actual_pixels(canvas_t *canvas)
        {
            if (canvas)
            {
                canvas->_actual = true;
            }
        }

        void canvas_zoom_to(canvas_t *canvas, float32_t zoom, vector2_t about_image)
        {
            if (canvas && zoom > 0.0f)
            {
                canvas->_zoom_to = zoom;
                canvas->_zoom_about = about_image;
                canvas->_zoom_requested = true;
            }
        }

        void canvas_step_zoom(canvas_t *canvas, int32_t direction)
        {
            if (canvas && direction)
            {
                canvas->_step += direction > 0 ? 1 : -1;
            }
        }

        void canvas_reveal(canvas_t *canvas, rectangle_t image_rectangle)
        {
            if (canvas)
            {
                canvas->_reveal = image_rectangle;
                canvas->_reveal_requested = true;
            }
        }

        vector2_t canvas_to_screen(const canvas_t &canvas, vector2_t image_point)
        {
            if (!canvas._frame.valid)
            {
                return image_point;
            }
            _canvas_map_t map = _canvas_map(canvas._frame);
            return {(float32_t)_canvas_map_x(map, image_point.x), (float32_t)_canvas_map_y(map, image_point.y)};
        }

        vector2_t canvas_from_screen(const canvas_t &canvas, vector2_t screen_point)
        {
            if (!canvas._frame.valid)
            {
                return screen_point;
            }
            _canvas_map_t map = _canvas_map(canvas._frame);
            return {(float32_t)_canvas_unmap_x(map, screen_point.x), (float32_t)_canvas_unmap_y(map, screen_point.y)};
        }

        // One axis of canvas_snap: the image's two edges and every guide across that axis.
        static float32_t _canvas_snap_axis(const canvas_t &canvas, float32_t value, canvas_axis_t guides, float32_t extent, float64_t unit, float32_t threshold_points)
        {
            float64_t reach = unit > 0.0 ? (float64_t)threshold_points / unit : 0.0;
            float32_t best = value;
            float64_t nearest = reach;
            float32_t candidates[2] = {0.0f, extent};
            for (uint32_t index = 0; index < 2; index++)
            {
                float64_t distance = fabs((float64_t)value - (float64_t)candidates[index]);
                if (distance <= nearest)
                {
                    nearest = distance;
                    best = candidates[index];
                }
            }
            for (uint32_t index = 0; index < canvas.guides.length; index++)
            {
                const canvas_guide_t &guide = canvas.guides.data[index];
                if (guide.axis != guides)
                {
                    continue;
                }
                float64_t distance = fabs((float64_t)value - (float64_t)guide.position);
                if (distance <= nearest)
                {
                    nearest = distance;
                    best = guide.position;
                }
            }
            return best;
        }

        // **What the view makes is whole pixels.** This is a raster canvas: at every zoom above 1 a
        // fractional edge cuts a drawn pixel in two, and a marquee and a guide sit on pixel edges in
        // every image tool. So the selection drag and the guides it drags round to the nearest
        // boundary - a half up, the rule the device grid is snapped by - after `canvas_snap`, which
        // stays fractional for an app's own tools. What an app sets is drawn where it says.
        static float32_t _canvas_whole(float64_t value) { return (float32_t)floor(value + 0.5); }

        static vector2_t _canvas_whole_point(vector2_t image_point) { return {_canvas_whole(image_point.x), _canvas_whole(image_point.y)}; }

        vector2_t canvas_snap(const canvas_t &canvas, vector2_t image_point, float32_t threshold_points)
        {
            if (!canvas._frame.valid || !(threshold_points > 0.0f))
            {
                return image_point;
            }
            _canvas_map_t map = _canvas_map(canvas._frame);
            float64_t unit_x = _canvas_span(map.edges.left, map.edges.right, map.width, map.unit);
            float64_t unit_y = _canvas_span(map.edges.top, map.edges.bottom, map.height, map.unit);
            // an x snaps to a guide *down* the image, a y to one across it
            return {_canvas_snap_axis(canvas, image_point.x, canvas_axis_t::vertical, (float32_t)map.width, unit_x, threshold_points),
                    _canvas_snap_axis(canvas, image_point.y, canvas_axis_t::horizontal, (float32_t)map.height, unit_y, threshold_points)};
        }

        // ---- the colors ---------------------------------------------------------------------------

        _canvas_tokens_t _canvas_theme(const theme_t &tokens)
        {
            _canvas_tokens_t out = {};
            out.guide = tokens.accent;
            out.guide_pair = tokens.text_on_accent;
            out.selection_outer = tokens.accent;
            out.selection_inner = tokens.text_on_accent;
            out.ruler = tokens.background;
            out.ruler_edge = tokens.border;
            out.ruler_mark = tokens.text_muted;
            out.ruler_pointer = tokens.text;
            out.ground = tokens.background_recessed;
            return out;
        }

        // The pixel grid is drawn over the **person's picture** and not over a token, so nothing in
        // the theme can promise it reads there (CANVAS_PIXEL_GRID_GREY).
        static const color_t _CANVAS_GRID_COLOR = {CANVAS_PIXEL_GRID_GREY, CANVAS_PIXEL_GRID_GREY, CANVAS_PIXEL_GRID_GREY, CANVAS_PIXEL_GRID_ALPHA};

        // ---- the gesture ---------------------------------------------------------------------------
        enum class _canvas_gesture_t : uint32_t
        {
            none = 0,
            press,      // a plain left press the drag threshold has not decided yet: a click, or a selection
            pan,        // Space + the left button, or the middle one
            select,     // the selection rectangle, from the threshold on
            guide_new,  // a guide dragged out of a ruler, held by the ruler
            guide_move, // a guide picked up by its grab strip
        };

        struct _canvas_selection_t // what Escape puts back of a selection: whether there was one, too
        {
            rectangle_t rectangle;
            bool has;
        };

        struct _canvas_state_t
        {
            _canvas_gesture_t gesture;
            bool press_pan;                           // the press began a pan, so nothing about it is the app's
            bool press_on_ruler;                      // the press landed on a ruler or the corner, which cover the image: nothing about it is the image's
            float64_t press_origin_x, press_origin_y; // the pan: the view's origin at the press, less anything a zoom moved since
            vector2_t anchor;                         // the selection: the image point the press was at
            uint32_t guide;                           // the guide a guide gesture is about
            canvas_axis_t axis;                       // a new guide's
            bool added;                               // the new guide is in the list: it crossed out of its ruler
            bool over_ruler;                          // the pointer is over the guide's own ruler - written while the drag runs, because the frame of the release has no pointer
            float32_t press_position;                 // a moved guide's position at the press
            uint32_t guide_count;                     // the list's length when the gesture began: any other length is an edit from outside, and the gesture is over
            _authoring_snapshot_t snapshot;           // the guides, or the selection, as the press found them
        };

        static void _canvas_state_release(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data);
            _canvas_state_t *state = (_canvas_state_t *)value;
            if (state)
            {
                _authoring_snapshot_free(&state->snapshot);
            }
        }

        static state_kind_t _canvas_state_kind(context_t owner)
        {
            return register_state(owner, "ui.canvas", sizeof(_canvas_state_t), alignof(_canvas_state_t), state_lifetime_t::while_declared, _canvas_state_release, nullptr);
        }

        static void _canvas_end(_canvas_state_t *state)
        {
            _authoring_snapshot_free(&state->snapshot);
            state->gesture = _canvas_gesture_t::none;
            state->added = false;
            state->over_ruler = false;
        }

        // ---- the view's arithmetic ---------------------------------------------------------------
        // The exact view: where image pixel (0, 0) is in the element's points, and the zoom.
        struct _canvas_view_t
        {
            float64_t origin_x, origin_y;
            float32_t zoom;
        };

        // What the view is laid out in: the viewport the rulers are taken out of, and the room the
        // container gives the image to scroll in.
        struct _canvas_layout_t
        {
            vector2_t viewport; // points
            float32_t ruler;    // points
            float32_t margin;   // points
            float32_t scale;
            uint32_t width, height;
        };

        static float64_t _canvas_unit(const _canvas_view_t &view, const _canvas_layout_t &layout)
        {
            return (float64_t)view.zoom / (float64_t)(layout.scale > 0.0f ? layout.scale : 1.0f);
        }

        static vector2_t _canvas_area(const _canvas_layout_t &layout)
        {
            return {maximum(layout.viewport.x - layout.ruler, 0.0f), maximum(layout.viewport.y - layout.ruler, 0.0f)};
        }

        static vector2_t _canvas_area_centre(const _canvas_layout_t &layout)
        {
            vector2_t area = _canvas_area(layout);
            return {layout.ruler + area.x * 0.5f, layout.ruler + area.y * 0.5f};
        }

        // **One axis of the room the view gives the image.** An image larger than the area scrolls a
        // margin past its edges, through the container's own offset and bars. One that fits has no
        // scroll range at all - there is nothing out of view to scroll to, so there is no bar, and a
        // wheel over it carries on to whatever the canvas sits in - and is placed by the canvas's own
        // origin, anywhere the whole of it stays in view. That second half is what keeps a zoom about
        // a point exact on an image smaller than the view, rather than only once it outgrows it: a
        // small image pinned to the centre would move every point but the middle one.
        struct _canvas_axis_t
        {
            bool scrolls;
            float64_t content;   // the container's content extent along it, points: exactly the viewport when nothing scrolls
            float64_t low, high; // the origin's range
        };

        static _canvas_axis_t _canvas_axis(float64_t viewport, float32_t ruler, float64_t image, float32_t margin)
        {
            _canvas_axis_t axis = {};
            float64_t area = viewport - (float64_t)ruler > 0.0 ? viewport - (float64_t)ruler : 0.0;
            axis.scrolls = image > area;
            if (axis.scrolls)
            {
                axis.content = (float64_t)ruler + image + 2.0 * (float64_t)margin;
                axis.low = (float64_t)ruler + area - image - (float64_t)margin;
                axis.high = (float64_t)ruler + (float64_t)margin;
            }
            else
            {
                axis.content = viewport;
                axis.low = (float64_t)ruler;
                axis.high = (float64_t)ruler + area - image;
            }
            return axis;
        }

        // The container's offset that places `origin`: on a scrolling axis the content begins a
        // margin before the image, and on one that fits there is nothing to offset.
        static float64_t _canvas_offset(const _canvas_axis_t &axis, float64_t origin, float32_t ruler, float32_t margin)
        {
            return axis.scrolls ? (float64_t)ruler + (float64_t)margin - origin : 0.0;
        }

        static float64_t _canvas_clamp_origin(const _canvas_axis_t &axis, float64_t origin) { return origin < axis.low ? axis.low : (origin > axis.high ? axis.high : origin); }

        static _canvas_axis_t _canvas_axis_x(const _canvas_view_t &view, const _canvas_layout_t &layout)
        {
            return _canvas_axis(layout.viewport.x, layout.ruler, (float64_t)layout.width * _canvas_unit(view, layout), layout.margin);
        }

        static _canvas_axis_t _canvas_axis_y(const _canvas_view_t &view, const _canvas_layout_t &layout)
        {
            return _canvas_axis(layout.viewport.y, layout.ruler, (float64_t)layout.height * _canvas_unit(view, layout), layout.margin);
        }

        static void _canvas_clamp(_canvas_view_t *view, const _canvas_layout_t &layout)
        {
            view->origin_x = _canvas_clamp_origin(_canvas_axis_x(*view, layout), view->origin_x);
            view->origin_y = _canvas_clamp_origin(_canvas_axis_y(*view, layout), view->origin_y);
        }

        // **A zoom holds the image point under `at` where it is**: read through the exact view, not
        // the drawn one, or the half pixel the drawing is snapped by is 32 image pixels at 1/64 and
        // is carried, magnified, into every notch after it.
        static void _canvas_zoom_about(_canvas_view_t *view, const _canvas_layout_t &layout, float32_t zoom, vector2_t at)
        {
            float64_t before = _canvas_unit(*view, layout);
            view->zoom = _canvas_clamp_zoom(zoom);
            float64_t after = _canvas_unit(*view, layout);
            if (!(before > 0.0))
            {
                return;
            }
            float64_t image_x = ((float64_t)at.x - view->origin_x) / before;
            float64_t image_y = ((float64_t)at.y - view->origin_y) / before;
            view->origin_x = (float64_t)at.x - image_x * after;
            view->origin_y = (float64_t)at.y - image_y * after;
        }

        // The whole image in the area inside the rulers, centred - at the zoom that fits, clamped.
        // **The zoom that fits is the largest one the axes say fits**: the answer is worked out in
        // float64 and kept as a float32, and narrowing rounds up as often as down - 182 / 48 does -
        // which leaves an image one rounding larger than its area. An axis that holds more than its
        // area scrolls, so that fit came with a margin past both edges and a bar over a picture that
        // is whole in view. Asking the axes themselves is what makes the two agree to the bit.
        static void _canvas_fit_view(_canvas_view_t *view, const _canvas_layout_t &layout)
        {
            vector2_t area = _canvas_area(layout);
            float64_t fit_x = layout.width ? (float64_t)area.x / (float64_t)layout.width : 1.0;
            float64_t fit_y = layout.height ? (float64_t)area.y / (float64_t)layout.height : 1.0;
            float64_t unit = fit_x < fit_y ? fit_x : fit_y;
            view->zoom = (float32_t)(unit * (float64_t)layout.scale);
            while (view->zoom > 0.0f && (_canvas_axis_x(*view, layout).scrolls || _canvas_axis_y(*view, layout).scrolls))
            {
                view->zoom = nextafterf(view->zoom, 0.0f);
            }
            view->zoom = _canvas_clamp_zoom(view->zoom);
            unit = _canvas_unit(*view, layout);
            view->origin_x = (float64_t)layout.ruler + ((float64_t)area.x - (float64_t)layout.width * unit) * 0.5;
            view->origin_y = (float64_t)layout.ruler + ((float64_t)area.y - (float64_t)layout.height * unit) * 0.5;
        }

        static void _canvas_centre_on(_canvas_view_t *view, const _canvas_layout_t &layout, vector2_t image_point)
        {
            float64_t unit = _canvas_unit(*view, layout);
            vector2_t centre = _canvas_area_centre(layout);
            view->origin_x = (float64_t)centre.x - (float64_t)image_point.x * unit;
            view->origin_y = (float64_t)centre.y - (float64_t)image_point.y * unit;
        }

        // The least scroll that brings a stretch of the image into the area; one larger than the
        // area is brought in from its leading edge.
        static float64_t _canvas_reveal_axis(float64_t origin, float64_t from, float64_t length, float64_t unit, float64_t low, float64_t high)
        {
            float64_t near = origin + from * unit;
            float64_t far = near + length * unit;
            if (far - near >= high - low || near < low)
            {
                return origin + (low - near);
            }
            if (far > high)
            {
                return origin + (high - far);
            }
            return origin;
        }

        static void _canvas_reveal_view(_canvas_view_t *view, const _canvas_layout_t &layout, rectangle_t rectangle)
        {
            float64_t unit = _canvas_unit(*view, layout);
            view->origin_x = _canvas_reveal_axis(view->origin_x, rectangle.x, rectangle.width, unit, layout.ruler, layout.viewport.x);
            view->origin_y = _canvas_reveal_axis(view->origin_y, rectangle.y, rectangle.height, unit, layout.ruler, layout.viewport.y);
        }

        // ---- what the solve is handed ----------------------------------------------------------------
        // In the frame's arena and not on canvas_view's stack: the callback runs inside `end`, long
        // after canvas_view has returned.
        struct _canvas_record_t
        {
            canvas_t *canvas;
            canvas_options_t options; // copied: the caller's may be on its stack. What it points at is the caller's to keep
            _canvas_tokens_t tokens;
            pyco::text::context_t text; // the rulers' labels
            pyco::text::text_style_t label_style;
            uint64_t id;
            _canvas_layout_t layout; // as canvas_view assumed it: last frame's viewport
            _canvas_view_t view;     // the view canvas_view settled on
            bool fresh;              // no frame has been laid out for this image: the solve fits or centres it with the viewport it has
            // the requests a fresh canvas answers inside the solve, where its viewport is known
            bool fit, actual, zoom_requested, reveal_requested;
            float32_t zoom_to;
            vector2_t zoom_about;
            int32_t step;
            rectangle_t reveal;
            // what the rulers mark and which guide is held
            bool pointer_valid;
            vector2_t pointer;  // points
            uint32_t held_item; // the guide whose grab item holds the pointer, which goes on being declared wherever it is; UINT32_MAX when none
        };

        static void _canvas_hairline_x(render_buffer_t buffer, float64_t x, float64_t top, float64_t bottom, float32_t scale, color_t color)
        {
            if (bottom > top)
            {
                add_rect(buffer, {(float32_t)x, (float32_t)top, 1.0f / scale, (float32_t)(bottom - top)}, {.fill = solid(color)});
            }
        }

        static void _canvas_hairline_y(render_buffer_t buffer, float64_t y, float64_t left, float64_t right, float32_t scale, color_t color)
        {
            if (right > left)
            {
                add_rect(buffer, {(float32_t)left, (float32_t)y, (float32_t)(right - left), 1.0f / scale}, {.fill = solid(color)});
            }
        }

        // The pixel grid: a hairline on every boundary between two pixels the view shows, on the
        // device column the drawn pixels change at. Bounded by the viewport over the zoom and never by
        // the image - a 4096-square image at 16 draws as many lines as fit on screen.
        static void _canvas_draw_grid(const _canvas_record_t &record, render_buffer_t buffer, const _canvas_map_t &map, vector2_t viewport)
        {
            float32_t scale = map.scale;
            float32_t ruler = record.layout.ruler;
            float64_t top = maximum(map.edges.top, (float64_t)ruler);
            float64_t bottom = minimum(map.edges.bottom, (float64_t)viewport.y);
            float64_t left = maximum(map.edges.left, (float64_t)ruler);
            float64_t right = minimum(map.edges.right, (float64_t)viewport.x);
            if (right <= left || bottom <= top)
            {
                return;
            }
            float64_t first = ceil(_canvas_unmap_x(map, left));
            float64_t last = floor(_canvas_unmap_x(map, right));
            for (float64_t column = first < 1.0 ? 1.0 : first; column <= last && column < (float64_t)map.width; column += 1.0)
            {
                _canvas_hairline_x(buffer, _canvas_column(map, column), top, bottom, scale, _CANVAS_GRID_COLOR);
            }
            first = ceil(_canvas_unmap_y(map, top));
            last = floor(_canvas_unmap_y(map, bottom));
            for (float64_t row = first < 1.0 ? 1.0 : first; row <= last && row < (float64_t)map.height; row += 1.0)
            {
                _canvas_hairline_y(buffer, _canvas_row(map, row), left, right, scale, _CANVAS_GRID_COLOR);
            }
        }

        // The guides across the area, on the column a boundary at that position is drawn at - so a
        // guide on a whole pixel is on the grid line there - and **a pair, as the selection is**: the
        // accent on the boundary and the color drawn on the accent beside it, before it, so the two
        // straddle the boundary between the pixels. A single accent line stands over the person's
        // picture, which is anything, and on the dark presets it does not even read against the
        // ground (test_ui_canvas_theme measures both).
        static void _canvas_draw_guides(const _canvas_record_t &record, render_buffer_t buffer, const _canvas_map_t &map, vector2_t viewport)
        {
            const canvas_t &canvas = *record.canvas;
            float32_t ruler = record.layout.ruler;
            float64_t pixel = 1.0 / (float64_t)map.scale;
            for (uint32_t index = 0; index < canvas.guides.length; index++)
            {
                const canvas_guide_t &guide = canvas.guides.data[index];
                if (guide.axis == canvas_axis_t::horizontal)
                {
                    float64_t y = _canvas_row(map, guide.position);
                    if (y >= (float64_t)ruler && y < (float64_t)viewport.y)
                    {
                        if (y - pixel >= (float64_t)ruler)
                        {
                            _canvas_hairline_y(buffer, y - pixel, ruler, viewport.x, map.scale, record.tokens.guide_pair);
                        }
                        _canvas_hairline_y(buffer, y, ruler, viewport.x, map.scale, record.tokens.guide);
                    }
                }
                else
                {
                    float64_t x = _canvas_column(map, guide.position);
                    if (x >= (float64_t)ruler && x < (float64_t)viewport.x)
                    {
                        if (x - pixel >= (float64_t)ruler)
                        {
                            _canvas_hairline_x(buffer, x - pixel, ruler, viewport.y, map.scale, record.tokens.guide_pair);
                        }
                        _canvas_hairline_x(buffer, x, ruler, viewport.y, map.scale, record.tokens.guide);
                    }
                }
            }
        }

        // The selection: a hairline in the accent just outside its edges and one in the color drawn
        // on the accent just inside them, the calendar's pair - so one of the two reads over any
        // picture, which is nothing a theme can promise about the picture itself.
        static void _canvas_draw_selection(const _canvas_record_t &record, render_buffer_t buffer, const _canvas_map_t &map)
        {
            const canvas_t &canvas = *record.canvas;
            if (!canvas.has_selection)
            {
                return;
            }
            float32_t pixel = 1.0f / map.scale;
            float64_t left = _canvas_column(map, canvas.selection.x);
            float64_t right = _canvas_column(map, (float64_t)canvas.selection.x + (float64_t)canvas.selection.width);
            float64_t top = _canvas_row(map, canvas.selection.y);
            float64_t bottom = _canvas_row(map, (float64_t)canvas.selection.y + (float64_t)canvas.selection.height);
            // an empty selection is a point, and a point is still a place: one device pixel across
            right = right > left ? right : left + pixel;
            bottom = bottom > top ? bottom : top + pixel;
            color_t outer = record.tokens.selection_outer;
            _canvas_hairline_y(buffer, top - pixel, left - pixel, right + pixel, map.scale, outer);
            _canvas_hairline_y(buffer, bottom, left - pixel, right + pixel, map.scale, outer);
            _canvas_hairline_x(buffer, left - pixel, top, bottom, map.scale, outer);
            _canvas_hairline_x(buffer, right, top, bottom, map.scale, outer);
            if (right - left < 2.0 * pixel || bottom - top < 2.0 * pixel)
            {
                return; // no room inside for a second line
            }
            color_t inner = record.tokens.selection_inner;
            _canvas_hairline_y(buffer, top, left, right, map.scale, inner);
            _canvas_hairline_y(buffer, bottom - pixel, left, right, map.scale, inner);
            _canvas_hairline_x(buffer, left, top + pixel, bottom - pixel, map.scale, inner);
            _canvas_hairline_x(buffer, right - pixel, top + pixel, bottom - pixel, map.scale, inner);
        }

        constexpr uint32_t CANVAS_RULER_TICKS = 512; // ticks one strip is ever asked for: a ruler thousands of points long at the spacing, with its minors

        // A ruler, in its own strip's points: the shared drawing (editors.cpp), handed the ticks at
        // whole image pixels from the value ladder, each on the device column its boundary is drawn
        // at. **Never a fraction of a pixel**: an image's coordinates are whole, so at a zoom where
        // the ladder would mark halves the marks are simply the whole ones.
        static void _canvas_draw_ruler(const _canvas_record_t &record, render_buffer_t buffer, const _canvas_map_t &map, vector2_t viewport, bool top)
        {
            float32_t ruler = record.layout.ruler;
            float32_t scale = map.scale;
            float32_t length = top ? viewport.x - ruler : viewport.y - ruler;
            if (!(length > 0.0f))
            {
                return;
            }
            float64_t first = top ? _canvas_unmap_x(map, ruler) : _canvas_unmap_y(map, ruler);
            float64_t last = top ? _canvas_unmap_x(map, viewport.x) : _canvas_unmap_y(map, viewport.y);
            allocator_t *scratch = allocator_temporary();
            tick_t *ticks = allocate_array<tick_t>(scratch, CANVAS_RULER_TICKS);
            _ruler_mark_t *marks = allocate_array<_ruler_mark_t>(scratch, CANVAS_RULER_TICKS);
            scale_t axis = scale_linear(first, last, 0.0f, length);
            uint32_t count = ticks && marks && scale_valid(axis) ? scale_ticks(axis, ticks, CANVAS_RULER_TICKS, {.minimum_spacing = CANVAS_RULER_SPACING}, scratch) : 0;
            uint32_t mark_count = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                const tick_t &tick = ticks[index];
                if (fabs(tick.value - floor(tick.value + 0.5)) > 1.0e-6)
                {
                    continue; // a fraction of a pixel
                }
                float64_t along = (top ? _canvas_column(map, tick.value) : _canvas_row(map, tick.value)) - (float64_t)ruler;
                if (along < 0.0 || along >= (float64_t)length)
                {
                    continue;
                }
                marks[mark_count++] = {(float32_t)along, tick.major, tick.label};
            }
            _ruler_t strip = {};
            strip.length = length;
            strip.thickness = ruler;
            strip.vertical = !top;
            strip.scale = scale;
            strip.ground = record.tokens.ruler;
            strip.edge = record.tokens.ruler_edge;
            strip.mark = record.tokens.ruler_mark;
            strip.pointer_color = record.tokens.ruler_pointer;
            strip.marks = marks;
            strip.mark_count = mark_count;
            strip.pointer_valid = record.pointer_valid;
            strip.pointer = (float32_t)(floor((float64_t)(top ? record.pointer.x : record.pointer.y) * (float64_t)scale) / (float64_t)scale - (float64_t)ruler);
            strip.text = record.text;
            strip.label_style = record.label_style;
            _authoring_draw_ruler(buffer, strip, scratch);
        }

        // Where the view is placed in this frame's solve. Normally where the container's offset puts
        // it - which follows the solve's clamp. A fresh canvas is fitted or centred with the viewport
        // it now has, answering the requests it was handed. And a viewport that is not the one the
        // offset was computed for is a resize: the image point at the area's centre stays there.
        static _canvas_view_t _canvas_place(_canvas_record_t *record, const viewport_t &viewport, bool *moved)
        {
            _canvas_layout_t layout = record->layout;
            layout.viewport = viewport.size;
            layout.scale = viewport.scale;
            _canvas_view_t view = record->view;
            *moved = false;
            if (record->fresh)
            {
                bool fit = record->fit || !(view.zoom > 0.0f);
                if (fit)
                {
                    _canvas_fit_view(&view, layout);
                }
                view.zoom = record->actual ? 1.0f : view.zoom;
                view.zoom = record->zoom_requested ? record->zoom_to : view.zoom;
                for (int32_t step = 0; step < (record->step < 0 ? -record->step : record->step); step++)
                {
                    view.zoom = _canvas_ladder_step(view.zoom, record->step > 0 ? 1 : -1);
                }
                view.zoom = _canvas_clamp_zoom(view.zoom);
                vector2_t middle = {(float32_t)layout.width * 0.5f, (float32_t)layout.height * 0.5f};
                _canvas_centre_on(&view, layout, record->zoom_requested ? record->zoom_about : middle);
                if (record->reveal_requested)
                {
                    _canvas_reveal_view(&view, layout, record->reveal);
                }
                _canvas_clamp(&view, layout);
                record->canvas->zoom = view.zoom;
                return view;
            }
            bool same = fabsf(viewport.size.x - record->layout.viewport.x) < 1.0e-3f && fabsf(viewport.size.y - record->layout.viewport.y) < 1.0e-3f;
            float64_t unit = _canvas_unit(view, layout);
            if (same)
            {
                // a scrolling axis follows the offset the solve settled on - its clamp included - and
                // one that fits keeps the origin the canvas worked out
                _canvas_axis_t across = _canvas_axis_x(view, layout);
                _canvas_axis_t down = _canvas_axis_y(view, layout);
                view.origin_x = across.scrolls ? (float64_t)layout.ruler + (float64_t)layout.margin - viewport.offset_x : _canvas_clamp_origin(across, view.origin_x);
                view.origin_y = down.scrolls ? (float64_t)layout.ruler + (float64_t)layout.margin - viewport.offset_y : _canvas_clamp_origin(down, view.origin_y);
                *moved = fabs(view.origin_x - record->view.origin_x) > 1.0e-6 || fabs(view.origin_y - record->view.origin_y) > 1.0e-6;
                return view;
            }
            vector2_t before = _canvas_area_centre(record->layout);
            vector2_t centre_image = {(float32_t)(((float64_t)before.x - view.origin_x) / unit), (float32_t)(((float64_t)before.y - view.origin_y) / unit)};
            _canvas_centre_on(&view, layout, centre_image);
            _canvas_clamp(&view, layout);
            *moved = true;
            return view;
        }

        static void _canvas_declare(void *user_data, builder_t builder, const viewport_t &viewport)
        {
            _canvas_record_t *record = (_canvas_record_t *)user_data;
            canvas_t *canvas = record->canvas;
            const canvas_options_t &options = record->options;
            bool moved = false;
            _canvas_view_t view = _canvas_place(record, viewport, &moved);
            float32_t scale = viewport.scale > 0.0f ? viewport.scale : 1.0f;
            float64_t unit = (float64_t)view.zoom / (float64_t)scale;
            _canvas_edges_t edges = _canvas_snap_edges(view.origin_x, view.origin_y, unit, options.width, options.height, scale);

            // the mapping every later call reads, and this frame's drawing with it
            _canvas_frame_t &frame = canvas->_frame;
            frame.origin_x = view.origin_x;
            frame.origin_y = view.origin_y;
            frame.unit = unit;
            frame.left = edges.left;
            frame.top = edges.top;
            frame.right = edges.right;
            frame.bottom = edges.bottom;
            frame.offset_x = viewport.offset_x;
            frame.offset_y = viewport.offset_y;
            frame.viewport = viewport.size;
            frame.ruler = record->layout.ruler;
            frame.scale = scale;
            frame.zoom = view.zoom;
            frame.width = options.width;
            frame.height = options.height;
            frame.moved = frame.moved || moved;
            frame.valid = true;
            _canvas_map_t map = _canvas_map(frame);
            vector2_t size = viewport.size;
            float32_t ruler = record->layout.ruler;
            box_t drawn = {};
            drawn.position = position_t::absolute;
            drawn.offset = {(float32_t)edges.left, (float32_t)edges.top};
            drawn.width = fixed((float32_t)(edges.right - edges.left));
            drawn.height = fixed((float32_t)(edges.bottom - edges.top));

            // 1. the checkerboard, one record under the whole image - its rectangle is the image's,
            //    already on the grid, so its snapped edges are the image's own
            if (options.checkerboard)
            {
                box_t checker = drawn;
                checker.id = "checker";
                checker.style.fill = checkerboard_paint(context(builder), CANVAS_CHECKER_SQUARE);
                ui::box(builder, checker);
            }
            // 2. the image: nearest from 1 up, where a pixel is at least a device pixel and a person
            //    is looking at pixels, and linear below it, where each device pixel stands for several
            paint_t picture = {};
            picture.kind = paint_kind_t::image;
            picture.color = {1.0f, 1.0f, 1.0f, 1.0f};
#if !defined(PYCO_NO_GRAPHICS)
            picture.texture = options.texture;
#endif
            picture.surface = options.surface;
            picture.source = {0.0f, 0.0f, (float32_t)options.width, (float32_t)options.height};
            picture.center_fit = image_fit_t::stretch;
            picture.sampling = view.zoom >= 1.0f ? image_sampling_t::nearest : image_sampling_t::linear;
            box_t image = drawn;
            image.id = "image";
            image.style.fill = picture;
            ui::box(builder, image);

            // 3. the overlay: the whole viewport, so its points are the element's and the app's
            //    draw needs no origin of its own; the rulers are declared after it and cover it
            box_t cover = {};
            cover.id = "overlay";
            cover.position = position_t::absolute;
            cover.width = fixed(size.x);
            cover.height = fixed(size.y);
            cover.overflow = overflow_t::clip;
            render_buffer_t overlay = element_render(builder, ui::box(builder, cover));
            if (options.pixel_grid && view.zoom >= (options.pixel_grid_zoom > 0.0f ? options.pixel_grid_zoom : CANVAS_PIXEL_GRID_ZOOM))
            {
                _canvas_draw_grid(*record, overlay, map, size);
            }
            _canvas_draw_guides(*record, overlay, map, size);
            _canvas_draw_selection(*record, overlay, map);
            if (options.draw)
            {
                options.draw(options.user_data, builder, canvas, overlay);
            }

            // 4. the rulers, fixed to the top and left edges, and their corner
            bool guides = (options.interactions & CANVAS_GUIDES) != 0;
            if (ruler > 0.0f)
            {
                item_options_t taking = {};
                taking.buttons = POINTER_BUTTON_LEFT;
                taking.drag = true;
                taking.no_blur = true; // the keyboard stays in the canvas, which is where Escape is
                taking.role = role_t::button;
                for (uint32_t which = 0; which < 2; which++)
                {
                    bool top = which == 0;
                    box_t strip = {};
                    strip.id = "ruler";
                    strip.key = which + 1;
                    strip.position = position_t::absolute;
                    strip.offset = top ? vector2_t{ruler, 0.0f} : vector2_t{0.0f, ruler};
                    strip.width = fixed(top ? maximum(size.x - ruler, 0.0f) : ruler);
                    strip.height = fixed(top ? ruler : maximum(size.y - ruler, 0.0f));
                    strip.overflow = overflow_t::clip;
                    taking.label = top ? "horizontal ruler" : "vertical ruler";
                    element_t element = guides ? item(builder, strip, taking).element : ui::box(builder, strip);
                    _canvas_draw_ruler(*record, element_render(builder, element), map, size, top);
                }
                box_t corner = {};
                corner.id = "corner";
                corner.position = position_t::absolute;
                corner.width = fixed(ruler);
                corner.height = fixed(ruler);
                corner.style.fill = solid(record->tokens.ruler);
                ui::box(builder, corner);
            }

            // 5. a grab strip per guide, last, so a press on one is the strip's over the image; the
            //    held one goes on being declared wherever it has gone, or the core would sweep the
            //    gesture it holds the moment it left the view
            if (!guides)
            {
                return;
            }
            item_options_t grabbing = {};
            grabbing.buttons = POINTER_BUTTON_LEFT;
            grabbing.drag = true;
            grabbing.no_blur = true;
            grabbing.role = role_t::slider;
            for (uint32_t index = 0; index < canvas->guides.length; index++)
            {
                const canvas_guide_t &guide = canvas->guides.data[index];
                bool across = guide.axis == canvas_axis_t::horizontal;
                float64_t at = across ? _canvas_row(map, guide.position) : _canvas_column(map, guide.position);
                float64_t low = (float64_t)ruler;
                float64_t high = (float64_t)(across ? size.y : size.x);
                bool held = record->held_item == index;
                if ((at < low || at >= high) && !held)
                {
                    continue;
                }
                at = at < low ? low : (at > high ? high : at);
                box_t strip = {};
                strip.id = "guide";
                strip.key = (uint64_t)index + 1;
                strip.position = position_t::absolute;
                if (across)
                {
                    strip.offset = {ruler, (float32_t)at - CANVAS_GUIDE_GRAB * 0.5f};
                    strip.width = fixed(maximum(size.x - ruler, 1.0f));
                    strip.height = fixed(CANVAS_GUIDE_GRAB);
                }
                else
                {
                    strip.offset = {(float32_t)at - CANVAS_GUIDE_GRAB * 0.5f, ruler};
                    strip.width = fixed(CANVAS_GUIDE_GRAB);
                    strip.height = fixed(maximum(size.y - ruler, 1.0f));
                }
                grabbing.cursor = across ? application::cursor_t::resize_ns : application::cursor_t::resize_ew;
                grabbing.label = across ? "horizontal guide" : "vertical guide";
                item(builder, strip, grabbing);
            }
        }

        // ---- the view ------------------------------------------------------------------------------

        static color_t _canvas_probe(const canvas_options_t &options, uint32_t x, uint32_t y, bool *valid)
        {
            const uint8_t *pixels = nullptr;
            uint32_t width = 0;
            uint32_t height = 0;
            if (options.pixels && options.pixels->pixels)
            {
                pixels = options.pixels->pixels;
                width = options.pixels->width;
                height = options.pixels->height;
            }
            else if (options.surface && options.surface->pixels)
            {
                pixels = options.surface->pixels;
                width = options.surface->width;
                height = options.surface->height;
            }
            *valid = pixels && x < width && y < height;
            if (!*valid)
            {
                return {};
            }
            const uint8_t *pixel = pixels + ((size_t)y * width + x) * 4;
            return {(float32_t)pixel[0] / 255.0f, (float32_t)pixel[1] / 255.0f, (float32_t)pixel[2] / 255.0f, (float32_t)pixel[3] / 255.0f};
        }

        static rectangle_t _canvas_normalised(vector2_t from, vector2_t to, uint32_t width, uint32_t height)
        {
            float32_t left = clamp(minimum(from.x, to.x), 0.0f, (float32_t)width);
            float32_t right = clamp(maximum(from.x, to.x), 0.0f, (float32_t)width);
            float32_t top = clamp(minimum(from.y, to.y), 0.0f, (float32_t)height);
            float32_t bottom = clamp(maximum(from.y, to.y), 0.0f, (float32_t)height);
            return {left, top, right - left, bottom - top};
        }

        static bool _canvas_same_rectangle(rectangle_t first, rectangle_t second)
        {
            return first.x == second.x && first.y == second.y && first.width == second.width && first.height == second.height;
        }

        // Escape: the guides or the selection back as the press found them, and the report of what
        // that changed.
        static void _canvas_cancel(_canvas_state_t *state, canvas_t *canvas, canvas_event_t *event)
        {
            if (state->gesture == _canvas_gesture_t::select)
            {
                _canvas_selection_t before = {};
                uint32_t length = 0;
                if (_authoring_snapshot_restore(state->snapshot, &before, &length, 1) && length == 1)
                {
                    bool differs = before.has != canvas->has_selection || (before.has && !_canvas_same_rectangle(before.rectangle, canvas->selection));
                    canvas->has_selection = before.has;
                    canvas->selection = before.rectangle;
                    event->selection_changed = event->selection_changed || differs;
                }
            }
            else if (state->gesture == _canvas_gesture_t::guide_new || state->gesture == _canvas_gesture_t::guide_move)
            {
                float32_t was = state->guide < canvas->guides.length ? canvas->guides.data[state->guide].position : 0.0f;
                uint32_t length = canvas->guides.length;
                // Refused, the guides stand as they are: the restore is asked only into room had.
                if (list_reserve(&canvas->guides, state->snapshot.length) && _authoring_snapshot_restore(state->snapshot, canvas->guides.data, &length, canvas->guides.capacity))
                {
                    canvas->guides.length = length;
                    event->guide = state->guide;
                    if (state->gesture == _canvas_gesture_t::guide_new)
                    {
                        event->guide_removed = event->guide_removed || state->added;
                    }
                    else if (state->guide < length && canvas->guides.data[state->guide].position != was)
                    {
                        event->guide_moved = true;
                    }
                }
            }
            _canvas_end(state);
        }

        canvas_event_t canvas_view(builder_t builder, canvas_t *canvas, const canvas_options_t &options, source_t source)
        {
            canvas_event_t event = {};
            if (!canvas)
            {
                set_error("ui::canvas_view: a canvas is required");
                return event;
            }
            if (!options.box.id)
            {
                set_error("ui::canvas_view: the canvas's box needs an id");
                return event;
            }
            if (!options.width || !options.height)
            {
                set_error("ui::canvas_view: the image's width and height are required");
                return event;
            }
            context_t owner = context(builder);
            float32_t points_scale = scale(builder);
            uint32_t interactions = options.interactions;
            float32_t ruler = options.rulers ? CANVAS_RULER_THICKNESS : 0.0f;

            box_t shell = options.box;
            shell.padding = {}; // the viewport's origin is the element's, which is what every mapping here is in
            shell.scrollbars = true;
            shell.free_pan = true; // an image is panned, not read: a two-finger drag goes the way the fingers do
            shell.source = source;
            shell.style = options.style;
            _canvas_tokens_t tokens = _canvas_theme(theme(builder));
            shell.style.fill = options.background.kind != paint_kind_t::unset ? options.background : solid(tokens.ground);

            item_t before = interaction(builder, shell);
            uint64_t canvas_id = before.id;
            _canvas_state_t *state = (_canvas_state_t *)write_state(builder, canvas_id, _canvas_state_kind(owner));
            if (!state)
            {
                return event;
            }
            if (!canvas->guides.allocator)
            {
                canvas->guides.allocator = allocator(owner); // the list is the caller's; a fresh one allocates where the context does, so a leak is seen
            }

            // ---- where the view is, before anything this frame moves it -------------------------------
            _canvas_frame_t &frame = canvas->_frame;
            bool fresh = !frame.valid || frame.width != options.width || frame.height != options.height;
            float32_t frame_scale = frame.scale > 0.0f ? frame.scale : points_scale;
            _canvas_layout_t layout = {};
            layout.viewport = fresh ? vector2_t{} : frame.viewport;
            layout.ruler = ruler;
            layout.margin = options.margin > 0.0f ? options.margin : CANVAS_MARGIN;
            layout.scale = points_scale;
            layout.width = options.width;
            layout.height = options.height;
            scroll_offset_t offset_now = scroll_offset(builder, canvas_id);
            _canvas_view_t view = {};
            view.zoom = fresh ? canvas->zoom : frame.zoom;
            if (!fresh)
            {
                // The origin as it was laid out, moved by exactly the scroll the core has applied since
                // - the wheel, a bar - and by nothing else: the pad and the rulers change what offset
                // stands for, and the image does not jump when either does.
                view.origin_x = frame.origin_x - (offset_now.x - frame.offset_x);
                view.origin_y = frame.origin_y - (offset_now.y - frame.offset_y);
            }
            _canvas_view_t start = {frame.origin_x, frame.origin_y, frame.zoom};

            // The pointer in the element's points, from where the element was last drawn - which is
            // the picture the input was resolved against. Both by the scale that picture was
            // solved at: `pointer` answers this frame's, so it is taken back
            // to the last one's - a factor of 1 to the bit while no zoom moves.
            vector2_t window_pointer = pointer(builder);
            float32_t then = points_scale / frame_scale;
            vector2_t at = {window_pointer.x * then - before.rectangle.x / frame_scale, window_pointer.y * then - before.rectangle.y / frame_scale};
            _canvas_map_t map = _canvas_map(frame);
            bool over_view = frame.valid && at.x >= 0.0f && at.y >= 0.0f && at.x < frame.viewport.x && at.y < frame.viewport.y;
            // **A ruler is not the image.** The strips and their corner are drawn over it, so the
            // pixel under one is a pixel nobody can see: the probe says nothing there, and a press
            // there begins nothing on the image - with guides off a strip is a box and the press
            // reaches this item, where it would start a selection or an app's stroke at a hidden
            // pixel. The pointer itself, its mark on the rulers and the wheel carry on as anywhere.
            bool over_ruler = over_view && frame.ruler > 0.0f && (at.x < frame.ruler || at.y < frame.ruler);
            vector2_t image_at = frame.valid ? vector2_t{(float32_t)_canvas_unmap_x(map, at.x), (float32_t)_canvas_unmap_y(map, at.y)} : vector2_t{};

            // ---- the items the solve declared last frame, answered by this frame's resolve --------------
            uint64_t ruler_ids[2] = {child_id(canvas_id, "ruler", 1), child_id(canvas_id, "ruler", 2)};
            item_t rulers[2] = {interaction(builder, ruler_ids[0]), interaction(builder, ruler_ids[1])};
            bool guides_on = (interactions & CANVAS_GUIDES) != 0;
            bool space = key_held(builder, application::key_t::space);

            // ---- has the gesture in flight ended? ------------------------------------------------------
            // Asked before anything is applied, because the frame that reports a release has no
            // travel and no pointer in it. **A gesture lives while the item holding it is held**: one
            // neither held nor released ended some other way - a window losing focus, a full queue -
            // and ends here as a release would.
            if (state->gesture == _canvas_gesture_t::guide_new || state->gesture == _canvas_gesture_t::guide_move)
            {
                if (canvas->guides.length != state->guide_count + (state->added ? 1u : 0u))
                {
                    _canvas_end(state); // the list changed behind the gesture: which guide is which is not known any more
                }
            }
            uint64_t holder_id = canvas_id;
            if (state->gesture == _canvas_gesture_t::guide_new)
            {
                holder_id = ruler_ids[state->axis == canvas_axis_t::horizontal ? 0 : 1];
            }
            else if (state->gesture == _canvas_gesture_t::guide_move)
            {
                holder_id = child_id(canvas_id, "guide", (uint64_t)state->guide + 1);
            }
            item_t holder = holder_id == canvas_id ? before : interaction(builder, holder_id);
            bool released = state->gesture != _canvas_gesture_t::none && holder.released;
            bool gone = state->gesture != _canvas_gesture_t::none && !released && !holder.held;
            _canvas_gesture_t ended = _canvas_gesture_t::none;
            if (released || gone)
            {
                ended = state->gesture;
                if ((ended == _canvas_gesture_t::guide_new && state->added) || ended == _canvas_gesture_t::guide_move)
                {
                    // dropped back on its ruler, by where the pointer was while the drag ran
                    if (state->over_ruler && state->guide < canvas->guides.length)
                    {
                        list_remove_ordered(&canvas->guides, state->guide);
                        event.guide_removed = true;
                        event.guide = state->guide;
                    }
                }
                if (ended == _canvas_gesture_t::select)
                {
                    event.selection_ended = true;
                }
                event.released = released && ended == _canvas_gesture_t::press;
                _canvas_end(state);
            }

            // ---- the presses that begin a gesture --------------------------------------------------------
            bool began_pan = false;
            if (state->gesture == _canvas_gesture_t::none && before.pressed && frame.valid)
            {
                state->press_on_ruler = over_ruler;
                bool pan = !over_ruler && (interactions & CANVAS_PAN) && (before.button == POINTER_BUTTON_MIDDLE || (before.button == POINTER_BUTTON_LEFT && space));
                state->press_pan = pan;
                if (pan)
                {
                    state->gesture = _canvas_gesture_t::pan;
                    state->press_origin_x = view.origin_x;
                    state->press_origin_y = view.origin_y;
                    began_pan = true;
                }
                else if (!over_ruler && before.button == POINTER_BUTTON_LEFT)
                {
                    state->gesture = _canvas_gesture_t::press;
                    state->anchor = _canvas_whole_point(options.snap_to_guides ? canvas_snap(*canvas, image_at, CANVAS_SNAP_DISTANCE) : image_at);
                    event.pressed = true;
                    event.button = POINTER_BUTTON_LEFT;
                }
            }
            for (uint32_t which = 0; guides_on && which < 2 && state->gesture == _canvas_gesture_t::none; which++)
            {
                if (rulers[which].pressed && rulers[which].button == POINTER_BUTTON_LEFT && frame.valid &&
                    _authoring_snapshot_take(&state->snapshot, allocator(owner), canvas->guides.data, canvas->guides.length, sizeof(canvas_guide_t)))
                {
                    state->gesture = _canvas_gesture_t::guide_new;
                    state->axis = which == 0 ? canvas_axis_t::horizontal : canvas_axis_t::vertical;
                    state->added = false;
                    state->over_ruler = true;
                    state->guide = canvas->guides.length;
                    state->guide_count = canvas->guides.length;
                    // At the press and not at the end of the gesture, as a part that only hands the
                    // keyboard on does: this gesture needs it while it is held, Escape on
                    // the canvas putting the guides back mid-drag.
                    focus(builder, canvas_id, focus_reason_t::pointer); // the keyboard to the canvas, where Escape is declared
                }
            }
            for (uint32_t index = 0; guides_on && index < canvas->guides.length && state->gesture == _canvas_gesture_t::none; index++)
            {
                item_t grab = interaction(builder, child_id(canvas_id, "guide", (uint64_t)index + 1));
                if (grab.pressed && grab.button == POINTER_BUTTON_LEFT &&
                    _authoring_snapshot_take(&state->snapshot, allocator(owner), canvas->guides.data, canvas->guides.length, sizeof(canvas_guide_t)))
                {
                    state->gesture = _canvas_gesture_t::guide_move;
                    state->guide = index;
                    state->axis = canvas->guides.data[index].axis;
                    state->press_position = canvas->guides.data[index].position;
                    state->over_ruler = false;
                    state->guide_count = canvas->guides.length;
                    focus(builder, canvas_id, focus_reason_t::pointer); // at the press, as the ruler's above: the drag needs Escape while it is held
                }
            }

            // ---- Escape, while there is something for it to put back ------------------------------------
            // The selection and the guides, which are the app's values; a pan moves only the view
            // and puts back nothing, so Escape is never declared for one.
            bool cancellable = state->gesture == _canvas_gesture_t::select || state->gesture == _canvas_gesture_t::guide_new || state->gesture == _canvas_gesture_t::guide_move;
            for (uint32_t key_index = 0; cancellable && key_index < before.key_count; key_index++)
            {
                if (before.keys[key_index].key == application::key_t::escape)
                {
                    _canvas_cancel(state, canvas, &event);
                    cancellable = false;
                }
            }

            // ---- the view: requests, then the gestures that move it ----------------------------------------
            // A fresh canvas answers its requests inside the solve, where its viewport is known.
            _canvas_record_t *record = allocate_struct<_canvas_record_t>(allocator_temporary());
            if (!record)
            {
                return event;
            }
            record->fresh = fresh;
            record->fit = canvas->_fit;
            record->actual = canvas->_actual;
            record->zoom_requested = canvas->_zoom_requested;
            record->zoom_to = canvas->_zoom_to;
            record->zoom_about = canvas->_zoom_about;
            record->step = canvas->_step;
            record->reveal_requested = canvas->_reveal_requested;
            record->reveal = canvas->_reveal;
            if (!fresh)
            {
                vector2_t centre = _canvas_area_centre(layout);
                if (canvas->zoom != frame.zoom)
                {
                    // set from outside: 0 is a fit, anything else a zoom about the view's centre
                    if (canvas->zoom > 0.0f)
                    {
                        _canvas_zoom_about(&view, layout, canvas->zoom, centre);
                    }
                    else
                    {
                        _canvas_fit_view(&view, layout);
                    }
                }
                if (canvas->_fit)
                {
                    _canvas_fit_view(&view, layout);
                }
                if (canvas->_actual)
                {
                    _canvas_zoom_about(&view, layout, 1.0f, centre);
                }
                if (canvas->_zoom_requested)
                {
                    float64_t unit = _canvas_unit(view, layout);
                    vector2_t stays = {(float32_t)(view.origin_x + (float64_t)canvas->_zoom_about.x * unit), (float32_t)(view.origin_y + (float64_t)canvas->_zoom_about.y * unit)};
                    _canvas_zoom_about(&view, layout, canvas->_zoom_to, stays);
                }
                for (int32_t step = 0; step < (canvas->_step < 0 ? -canvas->_step : canvas->_step); step++)
                {
                    _canvas_zoom_about(&view, layout, _canvas_ladder_step(view.zoom, canvas->_step > 0 ? 1 : -1), centre);
                }
                if (canvas->_reveal_requested)
                {
                    _canvas_reveal_view(&view, layout, canvas->_reveal);
                }
                // the pan: absolute travel from the press, never accumulated deltas
                if (state->gesture == _canvas_gesture_t::pan && before.held)
                {
                    view.origin_x = state->press_origin_x + (float64_t)(before.drag_total.x / frame_scale);
                    view.origin_y = state->press_origin_y + (float64_t)(before.drag_total.y / frame_scale);
                }
                // the zoom's gestures, about the pointer: a wheel notch is 2^(1/3), a trackpad's
                // fraction of one its own fraction, and a pinch the factor it reports
                float64_t before_zoom_x = view.origin_x;
                float64_t before_zoom_y = view.origin_y;
                bool zooms = (interactions & (CANVAS_ZOOM | CANVAS_WHEEL_ZOOM)) != 0;
                if (zooms && before.wheel.y != 0.0f)
                {
                    _canvas_zoom_about(&view, layout, view.zoom * powf(2.0f, before.wheel.y / CANVAS_ZOOM_NOTCHES), at);
                }
                if (zooms && before.pinch_scale > 0.0f && before.pinch_scale != 1.0f)
                {
                    _canvas_zoom_about(&view, layout, view.zoom * before.pinch_scale, at);
                }
                if (state->gesture == _canvas_gesture_t::pan)
                {
                    // a zoom in the middle of a pan moves where the pan stands, or the next frame's
                    // travel would put the view back where the zoom found it
                    state->press_origin_x += view.origin_x - before_zoom_x;
                    state->press_origin_y += view.origin_y - before_zoom_y;
                }
                _canvas_clamp(&view, layout);
                event.zoom_changed = view.zoom != start.zoom;
                event.view_changed = event.zoom_changed || view.origin_x != start.origin_x || view.origin_y != start.origin_y || frame.moved;
                canvas->zoom = view.zoom;
            }
            frame.moved = false;
            canvas->_fit = false;
            canvas->_actual = false;
            canvas->_zoom_requested = false;
            canvas->_step = 0;
            canvas->_reveal_requested = false;

            // ---- the selection and the guides, which read the pointer through last frame's picture ------
            if (state->gesture == _canvas_gesture_t::press && before.drag_started && (interactions & CANVAS_SELECT))
            {
                _canvas_selection_t found = {canvas->selection, canvas->has_selection};
                if (_authoring_snapshot_take(&state->snapshot, allocator(owner), &found, 1, sizeof(found)))
                {
                    state->gesture = _canvas_gesture_t::select;
                }
            }
            if (state->gesture == _canvas_gesture_t::select && before.held)
            {
                vector2_t to = _canvas_whole_point(options.snap_to_guides ? canvas_snap(*canvas, image_at, CANVAS_SNAP_DISTANCE) : image_at);
                rectangle_t drawn = _canvas_normalised(state->anchor, to, options.width, options.height);
                if (!canvas->has_selection || !_canvas_same_rectangle(drawn, canvas->selection))
                {
                    canvas->selection = drawn;
                    canvas->has_selection = true;
                    event.selection_changed = true;
                }
            }
            if (state->gesture == _canvas_gesture_t::guide_new && holder_id == ruler_ids[state->axis == canvas_axis_t::horizontal ? 0 : 1] && rulers[state->axis == canvas_axis_t::horizontal ? 0 : 1].held)
            {
                bool across = state->axis == canvas_axis_t::horizontal;
                state->over_ruler = across ? at.y < ruler : at.x < ruler;
                float32_t position = _canvas_whole(across ? image_at.y : image_at.x);
                if (!state->added && !state->over_ruler)
                {
                    list_push(&canvas->guides, {state->axis, position});
                    state->added = true;
                    state->guide = canvas->guides.length - 1;
                    event.guide_added = true;
                    event.guide = state->guide;
                }
                else if (state->added && state->guide < canvas->guides.length && canvas->guides.data[state->guide].position != position)
                {
                    canvas->guides.data[state->guide].position = position;
                    event.guide_moved = true;
                    event.guide = state->guide;
                }
            }
            if (state->gesture == _canvas_gesture_t::guide_move && state->guide < canvas->guides.length)
            {
                item_t grab = interaction(builder, child_id(canvas_id, "guide", (uint64_t)state->guide + 1));
                if (grab.held)
                {
                    bool across = state->axis == canvas_axis_t::horizontal;
                    state->over_ruler = across ? at.y < ruler : at.x < ruler;
                    float64_t unit = across ? _canvas_span(map.edges.top, map.edges.bottom, map.height, map.unit) : _canvas_span(map.edges.left, map.edges.right, map.width, map.unit);
                    float32_t travel = (across ? grab.drag_total.y : grab.drag_total.x) / frame_scale;
                    // no travel is no move: a press alone leaves an app's fractional guide where it is
                    float32_t position = travel == 0.0f ? state->press_position : _canvas_whole((float64_t)state->press_position + (float64_t)travel / unit);
                    if (canvas->guides.data[state->guide].position != position)
                    {
                        canvas->guides.data[state->guide].position = position;
                        event.guide_moved = true;
                        event.guide = state->guide;
                    }
                }
            }

            // ---- what the app is told about the pointer -----------------------------------------------------
            bool canvas_owns = began_pan || state->press_pan || state->gesture == _canvas_gesture_t::pan || state->gesture == _canvas_gesture_t::select ||
                               ended == _canvas_gesture_t::select || ended == _canvas_gesture_t::pan;
            event.pointer_valid = over_view && (before.hovered || before.held || state->gesture != _canvas_gesture_t::none);
            event.pointer = image_at;
            event.pointer_inside = event.pointer_valid && !over_ruler && image_at.x >= 0.0f && image_at.y >= 0.0f && image_at.x < (float32_t)options.width && image_at.y < (float32_t)options.height;
            if (event.pointer_inside)
            {
                event.pixel = _canvas_probe(options, (uint32_t)image_at.x, (uint32_t)image_at.y, &event.pixel_valid);
            }
            event.dragging = before.dragging && state->gesture == _canvas_gesture_t::press;
            event.clicked = before.clicked && !canvas_owns && !state->press_on_ruler && before.button == POINTER_BUTTON_LEFT;
            event.double_clicked = before.double_clicked && !canvas_owns && !state->press_on_ruler && before.button == POINTER_BUTTON_LEFT;
            event.context_menu = before.right_clicked && !state->press_on_ruler;

            // ---- the element ----------------------------------------------------------------------------------
            item_options_t taking = {};
            taking.focusable = interactions != 0;
            taking.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT | ((interactions & CANVAS_PAN) ? POINTER_BUTTON_MIDDLE : 0u);
            taking.drag = true;
            // the middle pans, on purpose, where it is taken; the right is the menu's and drags nothing
            taking.drag_buttons = POINTER_BUTTON_LEFT | ((interactions & CANVAS_PAN) ? POINTER_BUTTON_MIDDLE : 0u);
            taking.no_activation_keys = true; // Space is the pan's, never an activation
            if (interactions & (CANVAS_ZOOM | CANVAS_WHEEL_ZOOM))
            {
                taking.wheel = true;
                taking.wheel_modifiers = application::MODIFIER_CONTROL | application::MODIFIER_SUPER; // the page's otherwise, which is what lets a canvas sit in a scrolling page
                taking.wheel_notched = (interactions & CANVAS_WHEEL_ZOOM) != 0;                       // ... but for a mouse's notch: a trackpad's pan still pans
            }
            taking.pinch = (interactions & (CANVAS_ZOOM | CANVAS_WHEEL_ZOOM)) != 0;
            bool panning = state->gesture == _canvas_gesture_t::pan || ((interactions & CANVAS_PAN) && space && !over_ruler && (before.hovered || before.held));
            taking.cursor = panning ? application::cursor_t::move : application::cursor_t::arrow;
            taking.role = role_t::image;
            static const chord_t CANCEL[1] = {{application::key_t::escape, 0}};
            cancellable = state->gesture == _canvas_gesture_t::select || state->gesture == _canvas_gesture_t::guide_new || state->gesture == _canvas_gesture_t::guide_move;
            if (cancellable)
            {
                taking.keys = CANCEL;
                taking.key_count = 1;
            }

            // the content: the rulers, the image and its pad either side - at the zoom this frame has
            record->canvas = canvas;
            record->options = options;
            record->tokens = tokens;
            record->text = text_context(owner);
            record->label_style.face = face(builder);
            record->label_style.pixel_size = CANVAS_RULER_FONT * points_scale;
            record->id = canvas_id;
            record->layout = layout;
            record->view = view;
            record->pointer_valid = event.pointer_valid;
            record->pointer = at;
            record->held_item = state->gesture == _canvas_gesture_t::guide_move ? state->guide : UINT32_MAX;
            virtual_t content = {};
            _canvas_view_t sized = view;
            sized.zoom = fresh ? 0.0f : view.zoom; // a fresh canvas has no size yet: the solve fits it, and the bars follow a frame later
            _canvas_axis_t across = _canvas_axis_x(sized, layout);
            _canvas_axis_t down = _canvas_axis_y(sized, layout);
            content.content_width = across.content;
            content.content_height = down.content;
            content.declare = _canvas_declare;
            content.user_data = record;
            if (!fresh)
            {
                // written live, so this frame's solve places the view where it now is - the point
                // under the pointer back under it in the frame the wheel moved
                scroll_offset_t wanted = {_canvas_offset(across, view.origin_x, ruler, layout.margin), _canvas_offset(down, view.origin_y, ruler, layout.margin)};
                // a view that did not move is the same offset to within the arithmetic's last bits,
                // and a write for nothing would still be a write
                if (fabs(wanted.x - offset_now.x) > 1.0e-7 || fabs(wanted.y - offset_now.y) > 1.0e-7)
                {
                    set_scroll_offset(builder, canvas_id, wanted);
                }
            }
            virtual_item(builder, shell, taking, content, source);
            return event;
        }
    } // namespace ui
} // namespace pyco
