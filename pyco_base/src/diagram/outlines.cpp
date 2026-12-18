// pyco_base/src/diagram/outlines.cpp - a node's outline: the shape a flowchart draws a
// node as, headless, so a view, the router and an app with no view read one geometry. **An outline is a
// function of its footprint alone** - its kind, its width and its height as unturned - laid on the
// footprint's corner, then mirrored and turned by place()'s own mapping (graph.cpp). From here it
// answers four things: the outline as a polyline, the rectangle its words stand in, where a side's port
// meets it (place) and whether it holds a point.
//
// Every shape but the document is convex, and the document's foot is a function of x, so a line in from
// a side meets each outline first at one point. A curve is said here as what it is - an arc, a wave -
// and flattened only where a polyline is asked for, so place() and the containment are exact.

#include "internal.h"
#include <math.h>

namespace pyco
{
    namespace diagram
    {
        static constexpr float64_t _ROOT_TWO = 1.41421356237309504880;
        static constexpr float64_t _TAU = 6.28318530717958647692;

        // An outline's measures over its footprint, unturned: what each shape is drawn, placed and
        // held by beside its width and height.
        struct _measures_t
        {
            float64_t corner; // rounded and pill: the corners' radius
            float64_t slant;  // parallelogram: how far right its top edge stands of its bottom
            float64_t point;  // hexagon: how far its points stand out of its top and bottom edges
            float64_t foot;   // document: the wave's depth
            float64_t cap;    // cylinder: half the depth of each cap's ellipse
            float64_t bar;    // subroutine: how far in from each side its bars stand
        };

        static _measures_t _measures(outline_t outline, float64_t width, float64_t height)
        {
            _measures_t measures = {};
            float64_t shorter = minimum(width, height);
            switch (outline)
            {
            case outline_t::rounded:
                measures.corner = minimum((float64_t)OUTLINE_CORNER, shorter * 0.5);
                break;
            case outline_t::pill:
                measures.corner = shorter * 0.5;
                break;
            case outline_t::parallelogram:
                measures.slant = minimum((float64_t)OUTLINE_SLANT * height, width * 0.5);
                break;
            case outline_t::hexagon:
                measures.point = minimum((float64_t)OUTLINE_POINT * height, width * 0.5);
                break;
            case outline_t::document:
                measures.foot = (float64_t)OUTLINE_FOOT * height;
                break;
            case outline_t::cylinder:
                measures.cap = minimum((float64_t)OUTLINE_CAP * width, height * 0.25);
                break;
            case outline_t::subroutine:
                measures.bar = minimum((float64_t)OUTLINE_BAR, width * 0.25);
                break;
            case outline_t::none:
            case outline_t::rectangle:
            case outline_t::diamond:
            case outline_t::ellipse:
                break;
            }
            return measures;
        }

        // A document's foot at `x`: half its depth below and above its middle line, down on the left
        // half and up on the right.
        static float64_t _foot(float64_t width, float64_t height, float64_t foot, float64_t x)
        {
            return height - foot * 0.5 + foot * 0.5 * sin(_TAU * x / width);
        }

        // How far in from its side a rounded corner's arc stands at `along` that side, a side `extent`
        // long: nothing past the corners.
        static float64_t _corner_inset(float64_t radius, float64_t extent, float64_t along)
        {
            if (radius <= 0.0)
            {
                return 0.0;
            }
            float64_t into = along < radius ? radius - along : (along > extent - radius ? along - (extent - radius) : 0.0);
            return radius - sqrt(maximum(radius * radius - into * into, 0.0));
        }

        // How far in from its side a cap's or an ellipse's curve stands at `along` - the half
        // `half` across its middle, the curve's depth `depth`: depth (1 - sqrt(1 - q^2)).
        static float64_t _curve_inset(float64_t half, float64_t depth, float64_t along)
        {
            if (half <= 0.0)
            {
                return depth;
            }
            float64_t q = (along - half) / half;
            return depth - depth * sqrt(maximum(1.0 - q * q, 0.0));
        }

        // ---- where a side's port meets it --------------------------------------------------------

        static float64_t _left(outline_t outline, const _measures_t &measures, float64_t width, float64_t height, float64_t at)
        {
            switch (outline)
            {
            case outline_t::none:
            case outline_t::rectangle:
            case outline_t::subroutine:
                return 0.0;
            case outline_t::rounded:
            case outline_t::pill:
                return _corner_inset(measures.corner, height, at);
            case outline_t::diamond:
                return height > 0.0 ? width * 0.5 * fabs(at - height * 0.5) / (height * 0.5) : width * 0.5;
            case outline_t::parallelogram:
                return height > 0.0 ? measures.slant * (1.0 - at / height) : 0.0;
            case outline_t::hexagon:
                return height > 0.0 ? measures.point * fabs(at - height * 0.5) / (height * 0.5) : 0.0;
            case outline_t::document:
            {
                // the side runs down to the foot's middle line; below it the line in meets the wave
                float64_t middle = height - measures.foot * 0.5;
                if (at <= middle || measures.foot <= 0.0)
                {
                    return 0.0;
                }
                float64_t rise = minimum((at - middle) / (measures.foot * 0.5), 1.0);
                return width / _TAU * asin(rise);
            }
            case outline_t::cylinder:
            {
                float64_t cap = measures.cap;
                if (cap <= 0.0 || (at >= cap && at <= height - cap))
                {
                    return 0.0;
                }
                float64_t into = at < cap ? (cap - at) / cap : (at - (height - cap)) / cap;
                return width * 0.5 * (1.0 - sqrt(maximum(1.0 - into * into, 0.0)));
            }
            case outline_t::ellipse:
                return _curve_inset(height * 0.5, width * 0.5, at);
            }
            return 0.0;
        }

        static float64_t _right(outline_t outline, const _measures_t &measures, float64_t width, float64_t height, float64_t at)
        {
            switch (outline)
            {
            case outline_t::parallelogram:
                return height > 0.0 ? width - measures.slant * at / height : width;
            case outline_t::document:
            {
                // past the foot's middle line, the line in from the right meets the wave last on its
                // left half, where it is down
                float64_t middle = height - measures.foot * 0.5;
                if (at <= middle || measures.foot <= 0.0)
                {
                    return width;
                }
                float64_t rise = minimum((at - middle) / (measures.foot * 0.5), 1.0);
                return width * 0.5 - width / _TAU * asin(rise);
            }
            case outline_t::none:
            case outline_t::rectangle:
            case outline_t::subroutine:
            case outline_t::rounded:
            case outline_t::pill:
            case outline_t::diamond:
            case outline_t::hexagon:
            case outline_t::cylinder:
            case outline_t::ellipse:
                break;
            }
            return width - _left(outline, measures, width, height, at); // the rest are mirror images of themselves
        }

        static float64_t _top(outline_t outline, const _measures_t &measures, float64_t width, float64_t height, float64_t at)
        {
            switch (outline)
            {
            case outline_t::none:
            case outline_t::rectangle:
            case outline_t::subroutine:
            case outline_t::document:
                return 0.0;
            case outline_t::rounded:
            case outline_t::pill:
                return _corner_inset(measures.corner, width, at);
            case outline_t::diamond:
                return width > 0.0 ? height * 0.5 * fabs(at - width * 0.5) / (width * 0.5) : height * 0.5;
            case outline_t::parallelogram:
                return at < measures.slant ? height * (measures.slant - at) / measures.slant : 0.0;
            case outline_t::hexagon:
            {
                float64_t point = measures.point;
                if (point <= 0.0 || (at >= point && at <= width - point))
                {
                    return 0.0;
                }
                return height * 0.5 * (at < point ? point - at : at - (width - point)) / point;
            }
            case outline_t::cylinder:
                return _curve_inset(width * 0.5, measures.cap, at);
            case outline_t::ellipse:
                return _curve_inset(width * 0.5, height * 0.5, at);
            }
            return 0.0;
        }

        static float64_t _bottom(outline_t outline, const _measures_t &measures, float64_t width, float64_t height, float64_t at)
        {
            switch (outline)
            {
            case outline_t::parallelogram:
                return at > width - measures.slant ? height * (width - at) / measures.slant : height;
            case outline_t::document:
                return _foot(width, height, measures.foot, at);
            case outline_t::none:
            case outline_t::rectangle:
            case outline_t::subroutine:
            case outline_t::rounded:
            case outline_t::pill:
            case outline_t::diamond:
            case outline_t::hexagon:
            case outline_t::cylinder:
            case outline_t::ellipse:
                break;
            }
            return height - _top(outline, measures, width, height, at); // the rest are mirror images of themselves top to bottom
        }

        route_point_t _outline_meet(outline_t outline, float64_t width, float64_t height, side_t side, float64_t offset)
        {
            if (outline == outline_t::none)
            {
                // the side's own point, as place() has always put it
                switch (side)
                {
                case side_t::left:
                    return {0.0, offset};
                case side_t::right:
                    return {width, offset};
                case side_t::top:
                    return {offset, 0.0};
                case side_t::bottom:
                    return {offset, height};
                case side_t::automatic:
                    break;
                }
                return {0.0, 0.0};
            }
            _measures_t measures = _measures(outline, width, height);
            switch (side)
            {
            case side_t::left:
            {
                float64_t at = clamp(offset, 0.0, height); // an offset past its side held to it
                return {_left(outline, measures, width, height, at), at};
            }
            case side_t::right:
            {
                float64_t at = clamp(offset, 0.0, height);
                return {_right(outline, measures, width, height, at), at};
            }
            case side_t::top:
            {
                float64_t at = clamp(offset, 0.0, width);
                return {at, _top(outline, measures, width, height, at)};
            }
            case side_t::bottom:
            {
                float64_t at = clamp(offset, 0.0, width);
                return {at, _bottom(outline, measures, width, height, at)};
            }
            case side_t::automatic:
                break;
            }
            return {0.0, 0.0};
        }

        // ---- whether it holds a point ----------------------------------------------------------------

        static bool _holds(outline_t outline, float64_t width, float64_t height, float64_t u, float64_t v)
        {
            if (u < 0.0 || v < 0.0 || u > width || v > height)
            {
                return false;
            }
            _measures_t measures = _measures(outline, width, height);
            switch (outline)
            {
            case outline_t::none:
            case outline_t::rectangle:
            case outline_t::subroutine:
                return true;
            case outline_t::rounded:
            case outline_t::pill:
            {
                // inside the box but in a corner's square past its arc
                float64_t radius = measures.corner;
                float64_t across = u < radius ? radius - u : (u > width - radius ? u - (width - radius) : 0.0);
                float64_t down = v < radius ? radius - v : (v > height - radius ? v - (height - radius) : 0.0);
                return across * across + down * down <= radius * radius;
            }
            case outline_t::diamond:
                return width > 0.0 && height > 0.0 && fabs(u - width * 0.5) / (width * 0.5) + fabs(v - height * 0.5) / (height * 0.5) <= 1.0;
            case outline_t::parallelogram:
            case outline_t::hexagon:
                return u >= _left(outline, measures, width, height, v) && u <= _right(outline, measures, width, height, v);
            case outline_t::document:
                return v <= _foot(width, height, measures.foot, u);
            case outline_t::cylinder:
                return v >= _top(outline, measures, width, height, u) && v <= _bottom(outline, measures, width, height, u);
            case outline_t::ellipse:
            {
                if (width <= 0.0 || height <= 0.0)
                {
                    return false;
                }
                float64_t across = (u - width * 0.5) / (width * 0.5);
                float64_t down = (v - height * 0.5) / (height * 0.5);
                return across * across + down * down <= 1.0;
            }
            }
            return false;
        }

        // ---- the polyline --------------------------------------------------------------------------

        // A run of points appended to the caller's list, written straight into it: the value keeps no
        // scratch of its own - never the temporary, which a headless tool on the main thread never
        // rewinds and a thread pyco base did not make has none of (walks.cpp's rule).
        struct _run_t
        {
            list_t<route_point_t> *out;
            uint32_t first; // where this run began in it
        };

        static bool _same_point(const route_point_t &one, float64_t u, float64_t v) { return fabs(one.x - u) <= 1.0e-9 && fabs(one.y - v) <= 1.0e-9; }

        static void _push(_run_t *run, float64_t u, float64_t v)
        {
            if (run->out->length > run->first && _same_point(run->out->data[run->out->length - 1], u, v))
            {
                return; // a side of no length, as a pill's where its footprint is square
            }
            list_push(run->out, route_point_t{u, v});
        }

        // An arc of the ellipse about (`x`, `y`) with radii `across` and `down`, from angle `from` to
        // `to` (screen angles, y down: increasing is clockwise), its chords within `tolerance` of it; its
        // first point where `first`.
        static void _arc(_run_t *out, float64_t x, float64_t y, float64_t across, float64_t down, float64_t from, float64_t to, float64_t tolerance, bool first)
        {
            float64_t radius = maximum(across, down);
            float64_t step = radius > tolerance ? 2.0 * acos(1.0 - tolerance / radius) : _TAU * 0.25;
            uint32_t count = (uint32_t)maximum(1.0, ceil(fabs(to - from) / maximum(step, 1.0e-3)));
            for (uint32_t index = first ? 0 : 1; index <= count; index++)
            {
                float64_t angle = from + (to - from) * (float64_t)index / (float64_t)count;
                _push(out, x + across * cos(angle), y + down * sin(angle));
            }
        }

        static void _outline_unturned(outline_t outline, float64_t width, float64_t height, float64_t tolerance, _run_t *out)
        {
            _measures_t measures = _measures(outline, width, height);
            const float64_t quarter = _TAU * 0.25;
            switch (outline)
            {
            case outline_t::none:
            case outline_t::rectangle:
            case outline_t::subroutine:
                _push(out, 0.0, 0.0);
                _push(out, width, 0.0);
                _push(out, width, height);
                _push(out, 0.0, height);
                return;
            case outline_t::rounded:
            case outline_t::pill:
            {
                float64_t radius = measures.corner;
                _push(out, radius, 0.0);
                _arc(out, width - radius, radius, radius, radius, -quarter, 0.0, tolerance, true);
                _arc(out, width - radius, height - radius, radius, radius, 0.0, quarter, tolerance, true);
                _arc(out, radius, height - radius, radius, radius, quarter, 2.0 * quarter, tolerance, true);
                _arc(out, radius, radius, radius, radius, 2.0 * quarter, 3.0 * quarter, tolerance, true);
                break;
            }
            case outline_t::diamond:
                _push(out, width * 0.5, 0.0);
                _push(out, width, height * 0.5);
                _push(out, width * 0.5, height);
                _push(out, 0.0, height * 0.5);
                return;
            case outline_t::parallelogram:
                _push(out, measures.slant, 0.0);
                _push(out, width, 0.0);
                _push(out, width - measures.slant, height);
                _push(out, 0.0, height);
                return;
            case outline_t::hexagon:
                _push(out, measures.point, 0.0);
                _push(out, width - measures.point, 0.0);
                _push(out, width, height * 0.5);
                _push(out, width - measures.point, height);
                _push(out, measures.point, height);
                _push(out, 0.0, height * 0.5);
                return;
            case outline_t::document:
            {
                _push(out, 0.0, 0.0);
                _push(out, width, 0.0);
                // the foot from the right back to the left: a chord's error over a sine of amplitude a and
                // wavelength w is about a (tau / w)^2 dx^2 / 8
                float64_t amplitude = measures.foot * 0.5;
                float64_t bend = amplitude * (_TAU / maximum(width, 1.0e-9)) * (_TAU / maximum(width, 1.0e-9));
                float64_t stride = bend > 0.0 ? sqrt(8.0 * tolerance / bend) : width;
                uint32_t count = (uint32_t)clamp(ceil(width / maximum(stride, 1.0e-9)), 8.0, 4096.0);
                for (uint32_t index = 0; index <= count; index++)
                {
                    float64_t x = width - width * (float64_t)index / (float64_t)count;
                    _push(out, x, _foot(width, height, measures.foot, x));
                }
                break;
            }
            case outline_t::cylinder:
            {
                float64_t half = width * 0.5;
                float64_t cap = measures.cap;
                _arc(out, half, cap, half, cap, 2.0 * quarter, 4.0 * quarter, tolerance, true); // the top cap's far edge, left to right
                _arc(out, half, height - cap, half, cap, 0.0, 2.0 * quarter, tolerance, true);  // the bottom cap's near edge, right to left
                break;
            }
            case outline_t::ellipse:
                _arc(out, width * 0.5, height * 0.5, width * 0.5, height * 0.5, -quarter, 3.0 * quarter, tolerance, true);
                break;
            }
            // closed: the first point is not repeated at the end
            list_t<route_point_t> *points = out->out;
            if (points->length > out->first + 1 && _same_point(points->data[out->first], points->data[points->length - 1].x, points->data[points->length - 1].y))
            {
                points->length--;
            }
        }

        // Each point of `out` from `first` on, laid on the node: mirrored and turned by place()'s mapping
        // and moved to where the record stands.
        static void _lay(const node_description_t &node, float64_t width, float64_t height, list_t<route_point_t> *out, uint32_t first)
        {
            uint32_t turns = (uint32_t)node.turn & 3u;
            for (uint32_t index = first; index < out->length; index++)
            {
                route_point_t &point = out->data[index];
                float64_t u = point.x;
                float64_t v = point.y;
                _map_unturned(turns, node.mirror, width, height, &u, &v);
                point = {node.x + u, node.y + v};
            }
        }

        // The node's extents unturned: its own, swapped under a quarter turn or three.
        static void _unturned_extents(const node_description_t &node, float64_t *width, float64_t *height)
        {
            bool sideways = ((uint32_t)node.turn & 1u) != 0;
            *width = sideways ? (float64_t)node.height : (float64_t)node.width;
            *height = sideways ? (float64_t)node.width : (float64_t)node.height;
        }

        static float64_t _tolerance(float64_t tolerance) { return tolerance > 0.0 ? tolerance : 0.25; }

        // ---- the doors ------------------------------------------------------------------------------

        void outline_points(const node_description_t &node, float64_t tolerance, list_t<route_point_t> *out)
        {
            float64_t width = 0.0;
            float64_t height = 0.0;
            _unturned_extents(node, &width, &height);
            _run_t run = {out, out->length};
            _outline_unturned(node.outline, width, height, _tolerance(tolerance), &run);
            _lay(node, width, height, out, run.first);
        }

        void outline_lines(const node_description_t &node, float64_t tolerance, list_t<route_point_t> *out)
        {
            float64_t width = 0.0;
            float64_t height = 0.0;
            _unturned_extents(node, &width, &height);
            _measures_t measures = _measures(node.outline, width, height);
            const float64_t gap = NAN;
            bool drawn = node.outline == outline_t::subroutine || node.outline == outline_t::cylinder;
            if (drawn && out->length)
            {
                list_push(out, route_point_t{gap, gap}); // a run of its own after what the list held
            }
            _run_t run = {out, out->length};
            switch (node.outline)
            {
            case outline_t::subroutine:
                list_push(out, route_point_t{measures.bar, 0.0});
                list_push(out, route_point_t{measures.bar, height});
                list_push(out, route_point_t{gap, gap});
                list_push(out, route_point_t{width - measures.bar, 0.0});
                list_push(out, route_point_t{width - measures.bar, height});
                break;
            case outline_t::cylinder:
                // the top cap's near edge, left to right under its middle
                _arc(&run, width * 0.5, measures.cap, width * 0.5, measures.cap, _TAU * 0.5, 0.0, _tolerance(tolerance), true);
                break;
            case outline_t::none:
            case outline_t::rectangle:
            case outline_t::rounded:
            case outline_t::pill:
            case outline_t::diamond:
            case outline_t::parallelogram:
            case outline_t::hexagon:
            case outline_t::document:
            case outline_t::ellipse:
                return;
            }
            _lay(node, width, height, out, run.first);
        }

        bool outline_holds(const node_description_t &node, float64_t x, float64_t y)
        {
            float64_t width = 0.0;
            float64_t height = 0.0;
            _unturned_extents(node, &width, &height);
            float64_t u = x - node.x;
            float64_t v = y - node.y;
            _map_back((uint32_t)node.turn & 3u, node.mirror, width, height, &u, &v);
            return _holds(node.outline, width, height, u, v);
        }

        // The rectangle inside the outline - unturned, from its corner - that the words and their padding
        // may fill.
        static outline_box_t _inscribed(outline_t outline, float64_t width, float64_t height)
        {
            _measures_t measures = _measures(outline, width, height);
            switch (outline)
            {
            case outline_t::none:
            case outline_t::rectangle:
            case outline_t::rounded: // its corners clear of the padding: OUTLINE_CORNER (1 - 1 / sqrt 2) under OUTLINE_PADDING_Y
                return {0.0, 0.0, width, height};
            case outline_t::subroutine:
                return {measures.bar, 0.0, width - 2.0 * measures.bar, height};
            case outline_t::pill:
            {
                // its corners on the ends' arcs at forty-five degrees
                float64_t in = measures.corner * (1.0 - 1.0 / _ROOT_TWO);
                return {in, in, width - 2.0 * in, height - 2.0 * in};
            }
            case outline_t::diamond:
                return {width * 0.25, height * 0.25, width * 0.5, height * 0.5};
            case outline_t::parallelogram:
                return {measures.slant, 0.0, width - 2.0 * measures.slant, height};
            case outline_t::hexagon:
                return {measures.point, 0.0, width - 2.0 * measures.point, height};
            case outline_t::document:
                return {0.0, 0.0, width, height - measures.foot};
            case outline_t::cylinder:
                return {0.0, 2.0 * measures.cap, width, height - 3.0 * measures.cap};
            case outline_t::ellipse:
                return {width * 0.5 * (1.0 - 1.0 / _ROOT_TWO), height * 0.5 * (1.0 - 1.0 / _ROOT_TWO), width / _ROOT_TWO, height / _ROOT_TWO};
            }
            return {0.0, 0.0, width, height};
        }

        outline_box_t outline_inner(const node_description_t &node)
        {
            float64_t width = 0.0;
            float64_t height = 0.0;
            _unturned_extents(node, &width, &height);
            outline_box_t box = _inscribed(node.outline, width, height);
            // the padding inside it, none smaller than nothing: centred where it has no room
            float64_t inner_width = maximum(box.width - 2.0 * (float64_t)OUTLINE_PADDING_X, 0.0);
            float64_t inner_height = maximum(box.height - 2.0 * (float64_t)OUTLINE_PADDING_Y, 0.0);
            float64_t left = box.x + (box.width - inner_width) * 0.5;
            float64_t top = box.y + (box.height - inner_height) * 0.5;
            // laid on the node: its two corners mapped, still a rectangle under a quarter turn
            uint32_t turns = (uint32_t)node.turn & 3u;
            float64_t u0 = left;
            float64_t v0 = top;
            float64_t u1 = left + inner_width;
            float64_t v1 = top + inner_height;
            _map_unturned(turns, node.mirror, width, height, &u0, &v0);
            _map_unturned(turns, node.mirror, width, height, &u1, &v1);
            return {node.x + minimum(u0, u1), node.y + minimum(v0, v1), fabs(u1 - u0), fabs(v1 - v0)};
        }

        void outline_footprint(outline_t outline, float64_t inner_width, float64_t inner_height, float64_t *width, float64_t *height)
        {
            // the inscribed rectangle the words and their padding fill, then the footprint round it
            float64_t across = maximum(inner_width, 0.0) + 2.0 * (float64_t)OUTLINE_PADDING_X;
            float64_t down = maximum(inner_height, 0.0) + 2.0 * (float64_t)OUTLINE_PADDING_Y;
            switch (outline)
            {
            case outline_t::none:
            case outline_t::rectangle:
            case outline_t::rounded:
                *width = across;
                *height = down;
                return;
            case outline_t::subroutine:
                *width = across + 2.0 * (float64_t)OUTLINE_BAR; // the padding alone is wider than twice a bar, so a bar is never held to a quarter here
                *height = down;
                return;
            case outline_t::pill:
                // wide where the words are wider than tall: its height root two of theirs, its ends a
                // corner each; tall the other way round
                if (across >= down)
                {
                    *height = down * _ROOT_TWO;
                    *width = across + (_ROOT_TWO - 1.0) * down;
                }
                else
                {
                    *width = across * _ROOT_TWO;
                    *height = down + (_ROOT_TWO - 1.0) * across;
                }
                return;
            case outline_t::diamond:
                *width = 2.0 * across;
                *height = 2.0 * down;
                return;
            case outline_t::parallelogram:
                *width = across + 2.0 * (float64_t)OUTLINE_SLANT * down;
                *height = down;
                return;
            case outline_t::hexagon:
                *width = across + 2.0 * (float64_t)OUTLINE_POINT * down;
                *height = down;
                return;
            case outline_t::document:
                *width = across;
                *height = down / (1.0 - (float64_t)OUTLINE_FOOT);
                return;
            case outline_t::cylinder:
            {
                // its caps a fraction of its width, held to a quarter of its height where the words are short
                float64_t cap = (float64_t)OUTLINE_CAP * across;
                *width = across;
                *height = cap <= down ? down + 3.0 * cap : 4.0 * down;
                return;
            }
            case outline_t::ellipse:
                *width = across * _ROOT_TWO;
                *height = down * _ROOT_TWO;
                return;
            }
            *width = across;
            *height = down;
        }
    } // namespace diagram
} // namespace pyco
