// svg.cpp - the element walk: inherited presentation state in, shapes::figure_t out.
//
// Depth-first with the presentation state carried down by value, which is what makes
// inheritance through <g> a copy and an override rather than a lookup chain.
//
// An element's own `transform` is folded into its points as they are emitted, because a
// figure carries one transform for the whole drawing. That is also why a stroke width is
// scaled here: the geometry has already been moved into viewBox units by the time it is
// stored.

#include "internal.h"
#include <math.h>
#include <stdio.h>

namespace pyco
{
    namespace svg
    {
        // SVG's initial values, not zeroes: fill starts black and opaque, stroke starts off.
        struct state_t
        {
            shapes::transform_t transform;
            color_t fill;
            paint_source_t fill_source;
            color_t stroke;
            paint_source_t stroke_source;
            shapes::fill_rule_t fill_rule;
            float32_t stroke_width;
            shapes::cap_t cap;
            shapes::join_t join;
            float32_t miter_limit;
            float32_t opacity;
            float32_t fill_opacity;
            float32_t stroke_opacity;
            bool hidden; // display:none on an ancestor
        };

        static state_t _initial_state()
        {
            state_t state = {};
            state.transform = shapes::transform_identity();
            state.fill = {0, 0, 0, 1};
            state.fill_source = paint_source_t::color;
            state.stroke_source = paint_source_t::none;
            state.fill_rule = shapes::fill_rule_t::nonzero;
            state.stroke_width = 1.0f;
            state.cap = shapes::cap_t::butt;
            state.join = shapes::join_t::miter;
            state.miter_limit = 4.0f;
            state.opacity = 1.0f;
            state.fill_opacity = 1.0f;
            state.stroke_opacity = 1.0f;
            return state;
        }

        // ---- presentation attributes -------------------------------------------------------

        static bool _parse_opacity(parser_t *parser, const attribute_t &attribute, string_t text, float32_t *value)
        {
            attribute_t holder = attribute;
            holder.value = text;
            scanner_t scanner = _scanner(holder);
            float32_t number = 0.0f;
            if (!_read_number(&scanner, &number))
            {
                _error_at(parser, attribute, "'%.*s': expected a number or percentage", (int)attribute.name.length, attribute.name.data);
                return false;
            }
            if (!_at_end(scanner) && scanner.text[scanner.offset] == '%')
            {
                number /= 100.0f;
                scanner.offset++;
            }
            _skip_separators(&scanner);
            if (!_at_end(scanner))
            {
                _error_at(parser, attribute, "'%.*s': trailing text after the number", (int)attribute.name.length, attribute.name.data);
                return false;
            }
            *value = clamp(number, 0.0f, 1.0f);
            return true;
        }

        // One property, whether it arrived as an attribute or inside `style`. Returns false
        // only for a value that is wrong; a property this subset does not know is reported
        // by the caller, which can tell an attribute from a declaration.
        static bool _apply_property(parser_t *parser, const attribute_t &attribute, string_t name, string_t value, state_t *state, bool *known)
        {
            *known = true;
            if (string_equals(name, string("fill")))
            {
                return _parse_color(parser, attribute, value, &state->fill, &state->fill_source);
            }
            if (string_equals(name, string("stroke")))
            {
                return _parse_color(parser, attribute, value, &state->stroke, &state->stroke_source);
            }
            if (string_equals(name, string("fill-rule")))
            {
                if (string_equals(value, string("nonzero")))
                {
                    state->fill_rule = shapes::fill_rule_t::nonzero;
                    return true;
                }
                if (string_equals(value, string("evenodd")))
                {
                    state->fill_rule = shapes::fill_rule_t::even_odd;
                    return true;
                }
                _error_at(parser, attribute, "fill-rule: expected nonzero or evenodd, found '%.*s'", (int)value.length, value.data);
                return false;
            }
            if (string_equals(name, string("stroke-width")))
            {
                attribute_t holder = attribute;
                holder.value = value;
                float32_t width = 0.0f;
                if (!_parse_length(parser, holder, &width))
                {
                    return false;
                }
                state->stroke_width = width;
                return true;
            }
            if (string_equals(name, string("stroke-linecap")))
            {
                if (string_equals(value, string("butt")))
                {
                    state->cap = shapes::cap_t::butt;
                }
                else if (string_equals(value, string("round")))
                {
                    state->cap = shapes::cap_t::round;
                }
                else if (string_equals(value, string("square")))
                {
                    state->cap = shapes::cap_t::square;
                }
                else
                {
                    _error_at(parser, attribute, "stroke-linecap: expected butt, round or square, found '%.*s'", (int)value.length, value.data);
                    return false;
                }
                return true;
            }
            if (string_equals(name, string("stroke-linejoin")))
            {
                if (string_equals(value, string("miter")))
                {
                    state->join = shapes::join_t::miter;
                }
                else if (string_equals(value, string("round")))
                {
                    state->join = shapes::join_t::round;
                }
                else if (string_equals(value, string("bevel")))
                {
                    state->join = shapes::join_t::bevel;
                }
                else
                {
                    _error_at(parser, attribute, "stroke-linejoin: expected miter, round or bevel, found '%.*s'", (int)value.length, value.data);
                    return false;
                }
                return true;
            }
            if (string_equals(name, string("stroke-miterlimit")))
            {
                attribute_t holder = attribute;
                holder.value = value;
                scanner_t scanner = _scanner(holder);
                float32_t limit = 0.0f;
                if (!_read_number(&scanner, &limit) || limit < 1.0f)
                {
                    _error_at(parser, attribute, "stroke-miterlimit: expected a number of at least 1");
                    return false;
                }
                state->miter_limit = limit;
                return true;
            }
            if (string_equals(name, string("opacity")))
            {
                return _parse_opacity(parser, attribute, value, &state->opacity);
            }
            if (string_equals(name, string("fill-opacity")))
            {
                return _parse_opacity(parser, attribute, value, &state->fill_opacity);
            }
            if (string_equals(name, string("stroke-opacity")))
            {
                return _parse_opacity(parser, attribute, value, &state->stroke_opacity);
            }
            if (string_equals(name, string("display")))
            {
                if (string_equals(value, string("none")))
                {
                    state->hidden = true;
                    return true;
                }
                state->hidden = false;
                return true;
            }
            if (string_equals(name, string("color")))
            {
                return true; // only meaningful to currentColor, which is resolved by the caller drawing it
            }
            *known = false;
            return true;
        }

        // style="fill:none;stroke-width:2". Split on ';' and ':' and run each declaration
        // through the same handler the attributes use, so the two can never disagree.
        static bool _apply_style(parser_t *parser, const attribute_t &attribute, state_t *state)
        {
            string_t text = attribute.value;
            uint32_t index = 0;
            bool ok = true;
            while (index < text.length)
            {
                uint32_t stop = index;
                while (stop < text.length && text.data[stop] != ';')
                {
                    stop++;
                }
                uint32_t colon = index;
                while (colon < stop && text.data[colon] != ':')
                {
                    colon++;
                }
                if (colon < stop)
                {
                    string_t name = {text.data + index, colon - index};
                    string_t value = {text.data + colon + 1, stop - colon - 1};
                    while (name.length > 0 && (name.data[0] == ' ' || name.data[0] == '\t' || name.data[0] == '\n' || name.data[0] == '\r'))
                    {
                        name.data++;
                        name.length--;
                    }
                    while (name.length > 0 && (name.data[name.length - 1] == ' ' || name.data[name.length - 1] == '\t'))
                    {
                        name.length--;
                    }
                    while (value.length > 0 && (value.data[0] == ' ' || value.data[0] == '\t' || value.data[0] == '\n' || value.data[0] == '\r'))
                    {
                        value.data++;
                        value.length--;
                    }
                    while (value.length > 0 && (value.data[value.length - 1] == ' ' || value.data[value.length - 1] == '\t'))
                    {
                        value.length--;
                    }
                    if (name.length > 0)
                    {
                        bool known = false;
                        if (!_apply_property(parser, attribute, name, value, state, &known))
                        {
                            ok = false;
                        }
                        else if (!known)
                        {
                            _error_at(parser, attribute, "style: '%.*s' is not in pyco base's SVG subset", (int)name.length, name.data);
                            ok = false;
                        }
                    }
                }
                index = stop + 1;
            }
            return ok;
        }

        // Attributes that describe the document rather than the drawing: ignoring them
        // cannot change a pixel, so they are ignored rather than refused.
        static bool _is_ignorable_attribute(string_t name)
        {
            static const char *ignorable[] = {"id", "class", "role", "focusable", "tabindex", "version", "baseProfile",
                                              "shape-rendering", "color-rendering", "image-rendering", "text-rendering",
                                              "pointer-events", "color-interpolation", "color-interpolation-filters"};
            for (uint32_t index = 0; index < PYCO_COUNT_OF(ignorable); ++index)
            {
                if (string_equals(name, string(ignorable[index])))
                {
                    return true;
                }
            }
            // Anything with a prefix is in a foreign namespace - xml:, xlink:, inkscape:,
            // sodipodi: - and so is xmlns itself, plus the aria-/data- conventions.
            for (uint32_t index = 0; index < name.length; ++index)
            {
                if (name.data[index] == ':')
                {
                    return true;
                }
            }
            return (name.length >= 5 && memcmp(name.data, "xmlns", 5) == 0) ||
                   (name.length >= 5 && memcmp(name.data, "aria-", 5) == 0) ||
                   (name.length >= 5 && memcmp(name.data, "data-", 5) == 0);
        }

        // Geometry attributes belong to the element, not the presentation state; each shape
        // reads its own, so the generic pass must not complain about them.
        static bool _is_geometry_attribute(string_t name)
        {
            static const char *geometry[] = {"d", "x", "y", "width", "height", "rx", "ry", "cx", "cy", "r",
                                             "x1", "y1", "x2", "y2", "points", "viewBox", "preserveAspectRatio"};
            for (uint32_t index = 0; index < PYCO_COUNT_OF(geometry); ++index)
            {
                if (string_equals(name, string(geometry[index])))
                {
                    return true;
                }
            }
            return false;
        }

        static bool _apply_element_state(parser_t *parser, const element_t &element, state_t *state)
        {
            bool ok = true;
            for (uint32_t index = 0; index < element.attribute_count; ++index)
            {
                const attribute_t &attribute = element.attributes[index];
                if (string_equals(attribute.name, string("transform")))
                {
                    shapes::transform_t own = shapes::transform_identity();
                    if (!_parse_transform(parser, attribute, &own))
                    {
                        ok = false;
                        continue;
                    }
                    // The element's own transform applies inside the inherited one.
                    state->transform = shapes::transform_multiply(own, state->transform);
                    continue;
                }
                if (string_equals(attribute.name, string("style")))
                {
                    if (!_apply_style(parser, attribute, state))
                    {
                        ok = false;
                    }
                    continue;
                }
                if (_is_geometry_attribute(attribute.name) || _is_ignorable_attribute(attribute.name))
                {
                    continue;
                }
                bool known = false;
                if (!_apply_property(parser, attribute, attribute.name, attribute.value, state, &known))
                {
                    ok = false;
                }
                else if (!known)
                {
                    _error(parser, attribute.line, attribute.column, "<%.*s>: attribute '%.*s' is not in pyco base's SVG subset",
                           (int)element.name.length, element.name.data, (int)attribute.name.length, attribute.name.data);
                    ok = false;
                }
            }
            return ok;
        }

        // ---- emitting ------------------------------------------------------------------------

        // True when the transform scales both axes alike, which is what lets one stroke
        // width follow the geometry. A shear or an unequal scale would need a stroke whose
        // width varies with direction, and a figure cannot carry one.
        static bool _uniform_scale(const shapes::transform_t &transform, float32_t *scale)
        {
            float32_t column_one = sqrtf(transform.a * transform.a + transform.b * transform.b);
            float32_t column_two = sqrtf(transform.c * transform.c + transform.d * transform.d);
            float32_t dot = transform.a * transform.c + transform.b * transform.d;
            float32_t largest = column_one > column_two ? column_one : column_two;
            if (largest <= 0.0f)
            {
                *scale = 0.0f;
                return true;
            }
            if (fabsf(column_one - column_two) > largest * 1e-4f || fabsf(dot) > largest * largest * 1e-4f)
            {
                return false;
            }
            *scale = column_one;
            return true;
        }

        // True when some subpath has three points or more. A <line>, and a <polyline> of two
        // points, encloses nothing however it is filled - and SVG's initial fill is black, so
        // without this every such element would bake a path that can never draw.
        static bool _encloses_area(const shapes::path_t &path)
        {
            uint32_t in_subpath = 0;
            for (uint32_t index = 0; index < path.commands.length; ++index)
            {
                switch ((shapes::command_t)path.commands.data[index])
                {
                case shapes::command_t::move:
                    in_subpath = 1;
                    break;
                case shapes::command_t::close:
                    in_subpath = 0;
                    break;
                default:
                    in_subpath++;
                    break;
                }
                if (in_subpath >= 3)
                {
                    return true;
                }
            }
            return false;
        }

        static bool _emit(parser_t *parser, const element_t &element, shapes::figure_t *figure, const state_t &state, const shapes::path_t &geometry)
        {
            // **A refused room fails the parse, as any error does** - **asked first**:
            // an outline refused its first room is empty, and asked after the early return below it read as a path
            // that draws nothing, the parse answered whole without it. Hidden or not, a refused outline is not the file.
            if (geometry.refused)
            {
                _error(parser, element.line, element.column, "the room for this element's outline was refused");
                return false;
            }
            if (state.hidden || shapes::is_empty(geometry))
            {
                return true;
            }
            bool ok = true;
            // Fill first, then stroke: SVG's paint order, and the order the two paths have to
            // be in for a figure that draws them in sequence.
            for (uint32_t pass = 0; pass < 2; ++pass)
            {
                bool stroking = pass == 1;
                paint_source_t source = stroking ? state.stroke_source : state.fill_source;
                if (source == paint_source_t::none)
                {
                    continue;
                }
                if (!stroking && !_encloses_area(geometry))
                {
                    continue;
                }
                float32_t alpha = state.opacity * (stroking ? state.stroke_opacity : state.fill_opacity);
                color_t color = stroking ? state.stroke : state.fill;
                if (source == paint_source_t::current_color)
                {
                    color = {1, 1, 1, 1};
                }
                color.a *= alpha;
                if (color.a <= 0.0f)
                {
                    continue; // invisible either way, so it need not reach the figure at all
                }

                shapes::paint_t paint = {};
                paint.kind = stroking ? shapes::paint_kind_t::stroke : shapes::paint_kind_t::fill;
                paint.rule = state.fill_rule;
                paint.current_color = source == paint_source_t::current_color;
                paint.color = color;
                if (stroking)
                {
                    float32_t scale = 1.0f;
                    if (!_uniform_scale(state.transform, &scale))
                    {
                        _error(parser, element.line, element.column,
                               "<%.*s>: a stroke under a shearing or unequally scaled transform would have to vary in width, which a figure cannot carry",
                               (int)element.name.length, element.name.data);
                        ok = false;
                        continue;
                    }
                    if (state.stroke_width <= 0.0f)
                    {
                        continue; // a zero-width stroke paints nothing, and is not an error
                    }
                    paint.stroke.width = state.stroke_width * scale;
                    paint.stroke.cap = state.cap;
                    paint.stroke.join = state.join;
                    paint.stroke.miter_limit = state.miter_limit;
                }

                // the figure's room and the copy's, refused, fail the parse as the outline's does (above): never a figure
                // answered whole without a path, or with one whose points fell out of step
                uint32_t paints = figure->paints.length;
                shapes::path_t *target = shapes::figure_add(figure, paint);
                if (!target)
                {
                    if (paints >= shapes::MAXIMUM_FIGURE_PAINTS)
                    {
                        _error(parser, element.line, element.column, "too many distinct paints in one file (at most %u)", shapes::MAXIMUM_FIGURE_PAINTS);
                    }
                    else
                    {
                        _error(parser, element.line, element.column, "the room for this element's path was refused");
                    }
                    return false;
                }
                if (!list_reserve(&target->commands, geometry.commands.length) || !list_reserve(&target->points, geometry.points.length))
                {
                    target->refused = true;
                    _error(parser, element.line, element.column, "the room for this element's path was refused");
                    return false;
                }
                for (uint32_t index = 0; index < geometry.commands.length; ++index)
                {
                    list_push_reserved(&target->commands) = geometry.commands.data[index];
                }
                for (uint32_t index = 0; index < geometry.points.length; ++index)
                {
                    list_push_reserved(&target->points) = geometry.points.data[index];
                }
                shapes::transform_path(target, state.transform);
            }
            return ok;
        }

        // ---- the shape elements ---------------------------------------------------------------

        static bool _number_attribute(parser_t *parser, const element_t &element, const char *name, float32_t *value, bool *present)
        {
            const attribute_t *attribute = _find_attribute(element, name);
            *present = attribute != nullptr;
            if (!attribute)
            {
                return true;
            }
            return _parse_length(parser, *attribute, value);
        }

        static bool _build_rectangle(parser_t *parser, const element_t &element, shapes::path_t *path)
        {
            float32_t x = 0.0f, y = 0.0f, width = 0.0f, height = 0.0f, radius_x = 0.0f, radius_y = 0.0f;
            bool present = false, has_radius_x = false, has_radius_y = false;
            bool ok = _number_attribute(parser, element, "x", &x, &present);
            ok = _number_attribute(parser, element, "y", &y, &present) && ok;
            ok = _number_attribute(parser, element, "width", &width, &present) && ok;
            if (!present)
            {
                _error(parser, element.line, element.column, "<rect> needs a width");
                ok = false;
            }
            ok = _number_attribute(parser, element, "height", &height, &present) && ok;
            if (!present)
            {
                _error(parser, element.line, element.column, "<rect> needs a height");
                ok = false;
            }
            ok = _number_attribute(parser, element, "rx", &radius_x, &has_radius_x) && ok;
            ok = _number_attribute(parser, element, "ry", &radius_y, &has_radius_y) && ok;
            if (!ok || width <= 0.0f || height <= 0.0f)
            {
                return ok; // a zero-sized rect draws nothing, which SVG says explicitly
            }

            // One radius given stands in for the other, and both are clamped to half the side.
            if (has_radius_x && !has_radius_y)
            {
                radius_y = radius_x;
            }
            else if (has_radius_y && !has_radius_x)
            {
                radius_x = radius_y;
            }
            radius_x = clamp(radius_x, 0.0f, width * 0.5f);
            radius_y = clamp(radius_y, 0.0f, height * 0.5f);
            if (radius_x <= 0.0f || radius_y <= 0.0f)
            {
                shapes::add_rectangle(path, {x, y}, {x + width, y + height});
                return true;
            }
            // Built from arcs rather than shapes::add_rounded_rectangle because SVG's corners
            // may be elliptical, and that helper takes one radius.
            vector2_t radii = {radius_x, radius_y};
            shapes::move_to(path, {x + radius_x, y});
            shapes::line_to(path, {x + width - radius_x, y});
            shapes::arc_to(path, radii, 0.0f, false, true, {x + width, y + radius_y});
            shapes::line_to(path, {x + width, y + height - radius_y});
            shapes::arc_to(path, radii, 0.0f, false, true, {x + width - radius_x, y + height});
            shapes::line_to(path, {x + radius_x, y + height});
            shapes::arc_to(path, radii, 0.0f, false, true, {x, y + height - radius_y});
            shapes::line_to(path, {x, y + radius_y});
            shapes::arc_to(path, radii, 0.0f, false, true, {x + radius_x, y});
            shapes::close(path);
            return true;
        }

        static bool _build_ellipse(parser_t *parser, const element_t &element, shapes::path_t *path, bool circle)
        {
            float32_t center_x = 0.0f, center_y = 0.0f, radius_x = 0.0f, radius_y = 0.0f;
            bool present = false;
            bool ok = _number_attribute(parser, element, "cx", &center_x, &present);
            ok = _number_attribute(parser, element, "cy", &center_y, &present) && ok;
            if (circle)
            {
                ok = _number_attribute(parser, element, "r", &radius_x, &present) && ok;
                if (!present)
                {
                    _error(parser, element.line, element.column, "<circle> needs an r");
                    ok = false;
                }
                radius_y = radius_x;
            }
            else
            {
                ok = _number_attribute(parser, element, "rx", &radius_x, &present) && ok;
                if (!present)
                {
                    _error(parser, element.line, element.column, "<ellipse> needs an rx");
                    ok = false;
                }
                ok = _number_attribute(parser, element, "ry", &radius_y, &present) && ok;
                if (!present)
                {
                    _error(parser, element.line, element.column, "<ellipse> needs an ry");
                    ok = false;
                }
            }
            if (!ok || radius_x <= 0.0f || radius_y <= 0.0f)
            {
                return ok;
            }
            shapes::add_ellipse(path, {center_x, center_y}, {radius_x, radius_y});
            return true;
        }

        static bool _build_line(parser_t *parser, const element_t &element, shapes::path_t *path)
        {
            float32_t x1 = 0.0f, y1 = 0.0f, x2 = 0.0f, y2 = 0.0f;
            bool present = false;
            bool ok = _number_attribute(parser, element, "x1", &x1, &present);
            ok = _number_attribute(parser, element, "y1", &y1, &present) && ok;
            ok = _number_attribute(parser, element, "x2", &x2, &present) && ok;
            ok = _number_attribute(parser, element, "y2", &y2, &present) && ok;
            if (!ok)
            {
                return false;
            }
            shapes::move_to(path, {x1, y1});
            shapes::line_to(path, {x2, y2});
            return true;
        }

        static bool _build_polygon(parser_t *parser, const element_t &element, shapes::path_t *path, bool closed)
        {
            const attribute_t *attribute = _find_attribute(element, "points");
            if (!attribute)
            {
                _error(parser, element.line, element.column, "<%.*s> needs a points list", (int)element.name.length, element.name.data);
                return false;
            }
            scanner_t scanner = _scanner(*attribute);
            uint32_t count = 0;
            vector2_t point = {};
            for (;;)
            {
                _skip_separators(&scanner);
                if (_at_end(scanner))
                {
                    break;
                }
                float32_t x = 0.0f, y = 0.0f;
                if (!_read_number(&scanner, &x) || !_read_number(&scanner, &y))
                {
                    _error_at(parser, *attribute, "points: coordinates come in pairs");
                    return false;
                }
                point = {x, y};
                if (count == 0)
                {
                    shapes::move_to(path, point);
                }
                else
                {
                    shapes::line_to(path, point);
                }
                count++;
            }
            if (count == 0)
            {
                return true;
            }
            if (closed)
            {
                shapes::close(path);
            }
            return true;
        }

        // ---- the walk ---------------------------------------------------------------------

        static bool _walk(parser_t *parser, shapes::figure_t *figure, const element_t &parent, const state_t &inherited, uint32_t depth);

        static bool _child(parser_t *parser, shapes::figure_t *figure, const element_t &element, const state_t &inherited, uint32_t depth)
        {
            if (string_equals(element.name, string("title")) || string_equals(element.name, string("desc")) ||
                string_equals(element.name, string("metadata")))
            {
                return _skip_children(parser, element);
            }

            state_t state = inherited;
            bool ok = _apply_element_state(parser, element, &state);

            if (string_equals(element.name, string("g")))
            {
                return _walk(parser, figure, element, state, depth + 1) && ok;
            }

            shapes::path_t geometry = {};
            shapes::path_init(&geometry, parser->allocator);
            bool built = false;
            if (string_equals(element.name, string("path")))
            {
                const attribute_t *data = _find_attribute(element, "d");
                built = data ? _parse_path_data(parser, *data, &geometry) : true; // a <path> with no d draws nothing
            }
            else if (string_equals(element.name, string("rect")))
            {
                built = _build_rectangle(parser, element, &geometry);
            }
            else if (string_equals(element.name, string("circle")))
            {
                built = _build_ellipse(parser, element, &geometry, true);
            }
            else if (string_equals(element.name, string("ellipse")))
            {
                built = _build_ellipse(parser, element, &geometry, false);
            }
            else if (string_equals(element.name, string("line")))
            {
                built = _build_line(parser, element, &geometry);
            }
            else if (string_equals(element.name, string("polyline")))
            {
                built = _build_polygon(parser, element, &geometry, false);
            }
            else if (string_equals(element.name, string("polygon")))
            {
                built = _build_polygon(parser, element, &geometry, true);
            }
            else if (string_equals(element.name, string("svg")))
            {
                _error(parser, element.line, element.column, "a nested <svg> is not supported");
                shapes::path_free(&geometry);
                return _skip_children(parser, element) && false;
            }
            else
            {
                _error(parser, element.line, element.column, "<%.*s> is not in pyco base's SVG subset",
                       (int)element.name.length, element.name.data);
                shapes::path_free(&geometry);
                return _skip_children(parser, element) && false;
            }

            if (built && ok)
            {
                ok = _emit(parser, element, figure, state, geometry);
            }
            else
            {
                ok = false;
            }
            shapes::path_free(&geometry);
            // A shape element may still carry a <title>; its subtree is skipped either way.
            return _skip_children(parser, element) && ok;
        }

        static bool _walk(parser_t *parser, shapes::figure_t *figure, const element_t &parent, const state_t &inherited, uint32_t depth)
        {
            if (parent.self_closing)
            {
                return true;
            }
            if (depth >= MAXIMUM_DEPTH)
            {
                _error(parser, parent.line, parent.column, "nested more than %u deep", MAXIMUM_DEPTH);
                return false;
            }
            bool ok = true;
            for (;;)
            {
                node_t node = node_t::end;
                element_t element = {};
                if (!_read_node(parser, &node, &element))
                {
                    return false;
                }
                if (node == node_t::end)
                {
                    _error(parser, parent.line, parent.column, "<%.*s> is never closed", (int)parent.name.length, parent.name.data);
                    return false;
                }
                if (node == node_t::close)
                {
                    if (!string_equals(element.name, parent.name))
                    {
                        _error(parser, element.line, element.column, "</%.*s> closes <%.*s>",
                               (int)element.name.length, element.name.data, (int)parent.name.length, parent.name.data);
                        return false;
                    }
                    return ok;
                }
                if (!_child(parser, figure, element, inherited, depth))
                {
                    ok = false;
                    if (parser->error_count > 64)
                    {
                        _error(parser, element.line, element.column, "too many errors, stopping");
                        return false;
                    }
                }
            }
        }

        // ---- the root -------------------------------------------------------------------------

        static bool _root(parser_t *parser, shapes::figure_t *figure, const element_t &element, state_t *state)
        {
            const attribute_t *aspect = _find_attribute(element, "preserveAspectRatio");
            if (aspect)
            {
                // shapes::fit centres uniformly, which is exactly xMidYMid meet. Any other
                // value would change where the drawing lands, so it is refused rather than
                // quietly treated as the default.
                if (!string_equals(aspect->value, string("xMidYMid meet")) && !string_equals(aspect->value, string("xMidYMid")))
                {
                    _error_at(parser, *aspect, "preserveAspectRatio: only 'xMidYMid meet' is supported, found '%.*s'",
                              (int)aspect->value.length, aspect->value.data);
                    return false;
                }
            }

            const attribute_t *view_box = _find_attribute(element, "viewBox");
            if (view_box)
            {
                float32_t numbers[4] = {};
                uint32_t count = 0;
                if (!_parse_number_list(parser, *view_box, numbers, 4, &count))
                {
                    return false;
                }
                if (count != 4)
                {
                    _error_at(parser, *view_box, "viewBox takes four numbers (min-x min-y width height), found %u", count);
                    return false;
                }
                if (numbers[2] <= 0.0f || numbers[3] <= 0.0f)
                {
                    _error_at(parser, *view_box, "viewBox width and height must be positive");
                    return false;
                }
                figure->size = {numbers[2], numbers[3]};
                // Paths are stored in viewBox units starting at the origin, so the box's own
                // origin is folded away here and nothing downstream has to know about it.
                // Composed onto whatever the root's own transform set, not assigned over it.
                state->transform = shapes::transform_multiply(state->transform, shapes::transform_translate({-numbers[0], -numbers[1]}));
                return true;
            }

            float32_t width = 0.0f, height = 0.0f;
            bool has_width = false, has_height = false;
            bool ok = _number_attribute(parser, element, "width", &width, &has_width);
            ok = _number_attribute(parser, element, "height", &height, &has_height) && ok;
            if (!ok)
            {
                return false;
            }
            if (!has_width || !has_height || width <= 0.0f || height <= 0.0f)
            {
                _error(parser, element.line, element.column,
                       "<svg> needs a viewBox, or a width and height, to say what units its coordinates are in");
                return false;
            }
            figure->size = {width, height};
            return true;
        }

        // ---- the public entry points ------------------------------------------------------------

        result_t parse(const description_t &description)
        {
            result_t result = {};
            allocator_t *allocator = description.allocator ? description.allocator : allocator_default();
            arena_init(&result._arena, allocator, 4096);
            allocator_t arena = arena_allocator(&result._arena);

            parser_t parser = {};
            parser.text = description.source;
            parser.length = description.source ? (description.length ? description.length : strlen(description.source)) : 0;
            parser.line = 1;
            parser.name = description.name ? description.name : "<source>";
            parser.allocator = allocator;
            parser.arena = &arena;
            list_init(&parser.messages, parser.arena, 256);

            shapes::figure_init(&result.figure, allocator);

            if (!description.source || parser.length == 0)
            {
                _error(&parser, 1, 1, "empty document");
            }
            else
            {
                node_t node = node_t::end;
                element_t element = {};
                if (_read_node(&parser, &node, &element))
                {
                    if (node != node_t::open)
                    {
                        _error(&parser, 1, 1, "no root element");
                    }
                    else if (!string_equals(element.name, string("svg")))
                    {
                        _error(&parser, element.line, element.column, "the root element is <%.*s>, expected <svg>",
                               (int)element.name.length, element.name.data);
                    }
                    else
                    {
                        // The root carries presentation attributes like any other element,
                        // and in a real icon set it carries the important ones: an outline
                        // icon is fill="none" stroke="currentColor" stroke-width="2" on
                        // <svg>, with nothing on the paths at all.
                        state_t state = _initial_state();
                        bool root_ok = _apply_element_state(&parser, element, &state);
                        if (_root(&parser, &result.figure, element, &state) && root_ok)
                        {
                            _walk(&parser, &result.figure, element, state, 0);
                        }
                    }
                }
            }

            // 0-terminated at every append (`_error`), so whole however their room went; none, or none that had room,
            // is the empty text - never null, as the header says.
            result.messages = parser.messages.length ? parser.messages.data : "";
            result.ok = parser.error_count == 0;
            if (!result.ok)
            {
                // Whole or not at all: a half-parsed drawing that renders is worse than none,
                // because it looks like it worked.
                shapes::figure_clear(&result.figure);
            }
            return result;
        }

        result_t load(const char *path, allocator_t *allocator)
        {
            allocator_t *backing = allocator ? allocator : allocator_default();
            void *bytes = nullptr;
            size_t size = 0;
            // A value's length is a string_t's, 32 bits with a terminator after it: past that the
            // parser's spans would wrap.
            if (!filesystem::read(backing, path, &bytes, &size, UINT32_MAX - 1))
            {
                result_t result = {};
                arena_init(&result._arena, backing, 512);
                allocator_t arena = arena_allocator(&result._arena);
                // the line on the result's arena, 0-terminated by string_format; its room refused, the empty text -
                // never null, as the header says
                const char *text = string_format(&arena, "%s: %s\n", path ? path : "<null>", error());
                result.messages = text ? text : "";
                shapes::figure_init(&result.figure, backing);
                return result;
            }

            description_t description = {};
            description.source = (const char *)bytes;
            description.length = size;
            description.name = path;
            description.allocator = backing;
            result_t result = parse(description);
            free(backing, bytes, size + 1); // read() allocates size + 1 for the terminator
            return result;
        }

        void free(result_t *result)
        {
            PYCO_ASSERT(result);
            shapes::figure_free(&result->figure);
            arena_free(&result->_arena);
            *result = {};
        }
    } // namespace svg
} // namespace pyco
