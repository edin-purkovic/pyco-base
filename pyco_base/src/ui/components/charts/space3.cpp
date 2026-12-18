// pyco_base/src/ui/components/charts/space3.cpp - the camera and the order.
//
// A chart that rotates, projected on the CPU and emitted as ordinary quad records. The reason it
// is not rendered by `graphics` into an offscreen texture is in pyco_base.h above camera3_t and is
// worth repeating in one line: this way a 3D chart goes through the same renderer, the same clip
// stack, the same golden runner and the same inspector as everything else, and it works in the
// nographics build.
//
// **The order is the interesting part, and it is not one algorithm.** For a lattice - a surface or
// a bar field over a regular grid - the correct back-to-front order is a *traversal* order: the
// camera's azimuth picks one of four quadrants and the grid is walked rows-then-columns with each
// direction reversed or not according to it. Every cell is drawn after everything behind it,
// exactly, by construction: O(n), no comparison, no allocation. A centroid sort is not merely
// slower there, it is **wrong** - two adjacent quads of very different slope can sort the wrong way
// round, which shows as a tear along a ridge. Points have no extent, so a scatter sorts by depth
// and that is exact for its purpose. A supplied mesh cannot be ordered correctly in general, and
// that is stated rather than hidden.

#include "internal.h"
#include <math.h>
#include <string.h>

namespace pyco
{
    namespace ui
    {
        constexpr float32_t CHART3_DEFAULT_DISTANCE = 2.6f;
        constexpr float32_t CHART3_DEFAULT_FIELD_OF_VIEW = 0.9f;
        constexpr float32_t CHART3_MINIMUM_PLOT = 24.0f;

        // ---- the camera ----------------------------------------------------------------------
        // pyco base's convention throughout: left-handed, depth 0..1, column-major. Nothing here
        // flips anything.

        struct _camera_basis_t
        {
            vector3_t right, up, forward, eye;
            float32_t scale;  // scene units to points, orthographic
            vector2_t centre; // the plot's middle, in the element's own points
            bool perspective;
            float32_t focal;       // perspective: the field of view's edge at a depth of one
            float32_t half_extent; // perspective: what the field of view spans, half the plot's smaller side
        };

        static camera3_t _camera_defaults(camera3_t camera)
        {
            if (camera.distance <= 0.0f)
            {
                camera.distance = CHART3_DEFAULT_DISTANCE;
            }
            if (camera.field_of_view <= 0.0f)
            {
                camera.field_of_view = CHART3_DEFAULT_FIELD_OF_VIEW;
            }
            if (camera.azimuth == 0.0f && camera.elevation == 0.0f)
            {
                camera.azimuth = 0.7f; // a three-quarter view, which is what a 3D chart is read from
                camera.elevation = 0.45f;
            }
            return camera;
        }

        static _camera_basis_t _camera_basis(const camera3_t &camera, rectangle_t plot)
        {
            _camera_basis_t basis = {};
            float32_t cos_elevation = cosf(camera.elevation);
            vector3_t eye = {camera.target.x + camera.distance * cos_elevation * sinf(camera.azimuth),
                             camera.target.y + camera.distance * sinf(camera.elevation),
                             camera.target.z + camera.distance * cos_elevation * cosf(camera.azimuth)};
            basis.eye = eye;
            basis.forward = vector3_normalize(camera.target - eye);
            vector3_t world_up = {0.0f, 1.0f, 0.0f};
            basis.right = vector3_normalize(vector3_cross(world_up, basis.forward));
            basis.up = vector3_cross(basis.forward, basis.right);
            if (camera.roll != 0.0f)
            {
                float32_t c = cosf(camera.roll);
                float32_t s = sinf(camera.roll);
                vector3_t right = {basis.right.x * c + basis.up.x * s, basis.right.y * c + basis.up.y * s, basis.right.z * c + basis.up.z * s};
                vector3_t up = {basis.up.x * c - basis.right.x * s, basis.up.y * c - basis.right.y * s, basis.up.z * c - basis.right.z * s};
                basis.right = right;
                basis.up = up;
            }
            // The unit cube's diagonal is sqrt(3); leaving a margin keeps a rotating cube inside its
            // plot at every angle rather than clipping at the corners of some rotations only.
            //
            // **Orthographic projection is distance-independent**, so moving the eye changes nothing
            // a reader can see - which is exactly what "rotation works, zoom does nothing" was. The
            // camera's distance is still what a zoom moves, because that is the one number a
            // perspective camera would also use, and it is turned into a magnification *here*
            // instead of being ignored.
            //
            // A perspective camera's distance is already in its depth, so it takes no such
            // magnification: its field of view spans the plot's smaller side, as a camera's frame
            // does. It took both - the magnification and the depth - and a scale halved again
            // besides, so its scene came out at under half the size of an orthographic one and
            // zoomed with the square of the distance.
            float32_t extent = plot.width < plot.height ? plot.width : plot.height;
            basis.scale = extent / 2.2f * (CHART3_DEFAULT_DISTANCE / camera.distance);
            basis.centre = {plot.x + plot.width * 0.5f, plot.y + plot.height * 0.5f};
            basis.perspective = camera.perspective;
            basis.focal = 1.0f / tanf(camera.field_of_view * 0.5f);
            basis.half_extent = extent * 0.5f;
            return basis;
        }

        static vector2_t _project(const _camera_basis_t &basis, vector3_t point)
        {
            vector3_t relative = point - basis.eye;
            float32_t x = vector3_dot(relative, basis.right);
            float32_t y = vector3_dot(relative, basis.up);
            if (basis.perspective)
            {
                float32_t depth = vector3_dot(relative, basis.forward);
                depth = depth < 0.01f ? 0.01f : depth;
                float32_t factor = basis.focal / depth;
                return {basis.centre.x + x * factor * basis.half_extent, basis.centre.y - y * factor * basis.half_extent};
            }
            return {basis.centre.x + x * basis.scale, basis.centre.y - y * basis.scale};
        }

        static float32_t _depth(const _camera_basis_t &basis, vector3_t point)
        {
            return vector3_dot(point - basis.eye, basis.forward);
        }

        vector2_t chart3_project(const chart3_t &chart, vector3_t point)
        {
            _camera_basis_t basis = _camera_basis(chart.camera, chart.plot);
            return _project(basis, point);
        }

        // ---- shading -------------------------------------------------------------------------
        // One color per face from its normal against a **fixed** light. Fixed, so that rotating a
        // chart does not change what its colors mean: a light that moved with the camera would
        // make the same face a different color at every angle, which for a chart is a lie.

        static color_t _shade(color_t base, vector3_t normal, bool enabled)
        {
            if (!enabled)
            {
                return base;
            }
            static const vector3_t LIGHT = {0.40824829f, 0.81649658f, 0.40824829f}; // normalised (1, 2, 1)
            float32_t lambert = vector3_dot(vector3_normalize(normal), LIGHT);
            lambert = lambert < 0.0f ? -lambert : lambert; // a face seen from behind is lit as brightly
            float32_t amount = 0.55f + 0.45f * lambert;
            return {base.r * amount, base.g * amount, base.b * amount, base.a};
        }

        // ---- the frame -----------------------------------------------------------------------

        static void _chart3_gestures(builder_t builder, chart3_t *chart, const item_t &item, const chart3_options_t &options)
        {
            _chart3_frame_t *frame = &chart->_frame;
            float32_t points_scale = scale(builder);                                     // a travel since the press is this frame's to say in points
            frame->pointer = {item.pointer.x / item.scale, item.pointer.y / item.scale}; // last frame's pixels, by the scale they were solved at
            frame->pointer_inside = item.hovered || item.held;
            if (!options.interactions)
            {
                return;
            }
            if (item.pressed)
            {
                chart->_press_azimuth = chart->camera.azimuth;
                chart->_press_elevation = chart->camera.elevation;
            }
            if (item.dragging && (options.interactions & CHART3_ORBIT))
            {
                // Absolute travel from the press, like every other drag here - and the azimuth
                // **grows** with a rightward drag, so the scene turns the way the hand moves. It
                // was subtracted, which spins the model against the pointer: the one thing a person
                // notices immediately and cannot get used to.
                chart->camera.azimuth = chart->_press_azimuth + item.drag_total.x / points_scale * 0.01f;
                float32_t elevation = chart->_press_elevation + item.drag_total.y / points_scale * 0.01f;
                // stopped just short of the poles, where the up vector degenerates and the scene
                // would spin about nothing
                float32_t limit = 1.5533431f; // 89 degrees
                chart->camera.elevation = elevation < -limit ? -limit : (elevation > limit ? limit : elevation);
                chart->camera_set = true;
                chart->event.domain_changed = true;
            }
            if (item.wheel.y != 0.0f && (options.interactions & (CHART3_ZOOM | CHART3_WHEEL_ZOOM)))
            {
                float32_t factor = item.wheel.y > 0.0f ? 1.0f / (1.0f + item.wheel.y * 0.12f) : 1.0f - item.wheel.y * 0.12f;
                chart->camera.distance *= factor;
                chart->camera.distance = chart->camera.distance < 1.2f ? 1.2f : (chart->camera.distance > 20.0f ? 20.0f : chart->camera.distance);
                chart->camera_set = true;
            }
            if (item.pinch_scale > 0.0f && item.pinch_scale != 1.0f && (options.interactions & (CHART3_ZOOM | CHART3_WHEEL_ZOOM)))
            {
                chart->camera.distance /= item.pinch_scale;
                chart->camera_set = true;
            }
        }

        bool begin_chart3(builder_t builder, chart3_t *chart, const chart3_options_t &options, source_t source)
        {
            if (!chart)
            {
                return false;
            }
            chart->_frame = {};
            chart->picked = {};
            chart->event = {};
            _chart3_frame_t *frame = &chart->_frame;
            frame->options = options;
            if (!chart->camera_set)
            {
                chart->camera = _camera_defaults(options.camera);
            }
            box_t box = options.box_options;
            if (!box.id)
            {
                box.id = "chart3";
            }
            if (box.width.kind == extent_kind_t::fit && box.height.kind == extent_kind_t::fit)
            {
                box.width = grow();
                box.height = grow();
            }
            box.overflow = overflow_t::clip;
            const theme_t &tokens = theme(builder);
            // merged over the ground field by field, as the 2D frame's is: taken whole only when it
            // set a fill, a frame of a border alone was dropped
            style_t ground = {};
            ground.fill = solid(tokens.chart.plot_background.a > 0.0f ? tokens.chart.plot_background : tokens.background);
            box.style = merge_style(merge_style(ground, box.style), options.style);
            item_options_t item_options = {};
            item_options.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT;
            item_options.drag = (options.interactions & CHART3_ORBIT) != 0;
            item_options.wheel = (options.interactions & (CHART3_ZOOM | CHART3_WHEEL_ZOOM)) != 0;
            // gated always, and a mouse's notch let through where the chart owns its space: see CHART3_WHEEL_ZOOM
            item_options.wheel_modifiers = application::MODIFIER_CONTROL | application::MODIFIER_SUPER;
            item_options.wheel_notched = (options.interactions & CHART3_WHEEL_ZOOM) != 0;
            item_options.pinch = (options.interactions & (CHART3_ZOOM | CHART3_WHEEL_ZOOM)) != 0;
            item_options.relative_pointer = (options.interactions & CHART3_ORBIT) != 0; // an orbit may need more travel than the screen has
            item_options.role = role_t::image;
            item_options.label = options.title;
            item_t item = begin_item(builder, box, item_options, source);
            frame->active = true;
            frame->chart_id = item.id;
            frame->element = item.element.index;
            frame->mark_capacity = CHART_MAXIMUM_SERIES;
            frame->marks = allocate_array<_chart_mark_t>(allocator_temporary(), CHART_MAXIMUM_SERIES);
            if (!frame->marks)
            {
                frame->mark_capacity = 0;
            }
            chart->event.clicked = item.clicked;
            chart->event.context_menu = item.right_clicked;
            _chart3_gestures(builder, chart, item, options);
            return true;
        }

        _chart_mark_t *_chart3_record(builder_t builder, chart3_t *chart, _mark_kind_t kind, const series_t &series, const char *label, color_t color)
        {
            if (!chart || !chart->_frame.active)
            {
                set_error("ui: a chart3 mark outside begin_chart3 / end_chart3");
                return nullptr;
            }
            _chart3_frame_t *frame = &chart->_frame;
            if (frame->mark_count >= frame->mark_capacity)
            {
                return nullptr;
            }
            _chart_mark_t *mark = &((_chart_mark_t *)frame->marks)[frame->mark_count];
            *mark = {};
            mark->kind = kind;
            mark->series = series;
            mark->label = label;
            mark->index = frame->mark_count;
            mark->hidden = (chart->hidden_series >> (mark->index & 63)) & 1;
            mark->color = color.a > 0.0f ? color : chart_series_color(context(builder), frame->palette_next++, &mark->dashed);
            frame->mark_count++;
            return mark;
        }

        void chart3_custom(builder_t builder, chart3_t *chart, chart3_draw_t draw, void *user_data, const custom_options_t &options)
        {
            _chart_mark_t *mark = _chart3_record(builder, chart, _mark_kind_t::custom, {}, options.label, options.color);
            if (!mark)
            {
                return;
            }
            mark->draw = (chart_draw_t)(void *)draw; // one slot; the frame knows which kind of chart it is in
            mark->user_data = user_data;
            mark->options.custom = options;
            mark->has_extent = options.has_extent;
            mark->x_minimum = options.x_minimum;
            mark->x_maximum = options.x_maximum;
            mark->y_minimum = options.y_minimum;
            mark->y_maximum = options.y_maximum;
        }

        // ---- the axis box --------------------------------------------------------------------
        // The twelve edges and the grid on the three walls *behind* the scene. Which walls are
        // behind is the same quadrant question the traversal order asks, so it is asked once.

        static void _draw_box(render_buffer_t buffer, const _camera_basis_t &basis, color_t edge, color_t grid, const chart3_options_t &options)
        {
            static const uint32_t EDGES[12][2] = {{0, 1}, {1, 3}, {3, 2}, {2, 0}, {4, 5}, {5, 7}, {7, 6}, {6, 4}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
            vector3_t corners[8];
            for (uint32_t index = 0; index < 8; index++)
            {
                corners[index] = {(index & 1) ? 0.5f : -0.5f, (index & 4) ? 0.5f : -0.5f, (index & 2) ? 0.5f : -0.5f};
            }
            if (options.grid_walls)
            {
                // the three walls the camera is not on the near side of
                bool far_x = basis.eye.x < 0.0f;
                bool far_z = basis.eye.z < 0.0f;
                bool far_y = basis.eye.y > 0.0f;
                for (uint32_t step = 1; step < 5; step++)
                {
                    float32_t t = -0.5f + (float32_t)step * 0.2f;
                    float32_t wall_x = far_x ? 0.5f : -0.5f;
                    float32_t wall_z = far_z ? 0.5f : -0.5f;
                    float32_t wall_y = far_y ? 0.5f : -0.5f;
                    vector2_t line[2];
                    line[0] = _project(basis, {wall_x, -0.5f, t});
                    line[1] = _project(basis, {wall_x, 0.5f, t});
                    add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(grid)});
                    line[0] = _project(basis, {wall_x, t, -0.5f});
                    line[1] = _project(basis, {wall_x, t, 0.5f});
                    add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(grid)});
                    line[0] = _project(basis, {-0.5f, t, wall_z});
                    line[1] = _project(basis, {0.5f, t, wall_z});
                    add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(grid)});
                    line[0] = _project(basis, {t, -0.5f, wall_z});
                    line[1] = _project(basis, {t, 0.5f, wall_z});
                    add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(grid)});
                    line[0] = _project(basis, {-0.5f, wall_y, t});
                    line[1] = _project(basis, {0.5f, wall_y, t});
                    add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(grid)});
                    line[0] = _project(basis, {t, wall_y, -0.5f});
                    line[1] = _project(basis, {t, wall_y, 0.5f});
                    add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(grid)});
                }
            }
            if (options.box)
            {
                for (uint32_t index = 0; index < 12; index++)
                {
                    vector2_t line[2] = {_project(basis, corners[EDGES[index][0]]), _project(basis, corners[EDGES[index][1]])};
                    add_stroke(buffer, line, 2, {.width = pixels(1), .paint = solid(edge)});
                }
            }
        }

        // ---- the axes' words -----------------------------------------------------------------
        // The tick labels and the axes' names, on the edges **nearest** the eye, outside the box and
        // drawn after the marks. They stood on the edges away from it - the comment said nearest and
        // the sign said the opposite - so a scene of any height covered them: a bar field showed its
        // top label alone and an axis named "column" showed "co". x's labels run under the bottom
        // edge on the eye's side of z, y's under the one on its side of x, and z's up the vertical
        // edge at the box's left silhouette.
        //
        // Billboarded - laid out in 2D, so they are readable at every angle and never sheared - and
        // so placed on the screen, the way a plane's labels are: each a gap clear of its edge's drawn
        // line on the side away from the box, and a name beyond its axis's labels at the edge's
        // middle, z's over the top of its edge. A fixed step out in the scene put a label on its own
        // edge wherever that step pointed at the eye. The scene is fitted to leave them their band
        // (`_scene_fit`), and a word is still left out where it would overlap one already placed or
        // leave the room: an edge seen nearly end on bunches its labels, a corner two axes share
        // puts two of them together, a zoomed camera takes the band back, and half a number reads as
        // a different number. The names go first, since they say what the numbers are, then z's
        // labels, which are what the chart measures - the floor's say where.
        //
        // The three scales sit on the three **scene** axes, and the mapping is not the obvious one:
        // chart.x is scene x, chart.y is scene z (the lattice's rows) and chart.z is scene y, which
        // is height. Labelling them in declaration order puts the row axis up the vertical edge,
        // which is what it did.

        constexpr float32_t AXIS_WORD_CLEARANCE = 2.0f; // the least room between two words

        struct _axis_word_t
        {
            const char *text;
            pyco::text::paragraph_t paragraph;
            vector2_t size;     // in the element's points
            float32_t position; // along its edge, 0 to 1; a name's is the middle
            uint32_t axis;
            bool name;
            rectangle_t box; // where it is placed
            bool drawn;
        };

        struct _axis_words_t
        {
            _axis_word_t *words;
            uint32_t count;
            float32_t across; // the room they need beside the box: the gap and the widest label, or z's name
            float32_t down;   // ... and above or below it: a line of labels and one of names under it, z's name over it
        };

        // What each axis says - its labels and its name, laid out and not yet placed - and the band
        // they need around the box. Asked before the scene is fitted, which is what leaves them it.
        static _axis_words_t _axis_words(builder_t builder, const chart3_options_t &options, const chart3_t &chart, allocator_t *scratch)
        {
            _axis_words_t out = {};
            pyco::text::text_style_t style = {};
            style.face = face(builder);
            style.pixel_size = font_size(builder) * 0.9f * scale(builder);
            pyco::text::context_t text = text_context(context(builder));
            float32_t points_scale = scale(builder);
            uint32_t capacity = 3 + 3 * CHART_MAXIMUM_TICKS;
            out.words = allocate_array<_axis_word_t>(scratch, capacity);
            tick_t *ticks = allocate_array<tick_t>(scratch, CHART_MAXIMUM_TICKS);
            if (!out.words || !ticks)
            {
                out.words = nullptr;
                return out;
            }
            const scale_t *scales[3] = {&chart.x, &chart.y, &chart.z};
            const axis3_options_t *axes[3] = {&options.x, &options.y, &options.z};
            float32_t line = 0.0f;
            float32_t widest = 0.0f;
            bool floor_labelled = false, floor_named = false, upright_named = false;
            for (uint32_t axis = 0; axis < 3; axis++)
            {
                const axis3_options_t &said = *axes[axis];
                if (said.hidden)
                {
                    continue;
                }
                scale_t flat = *scales[axis];
                if (options.axis_labels && scale_valid(flat))
                {
                    flat.range_minimum = 0.0f;
                    flat.range_maximum = 1.0f;
                    // the axis's own words on its labels - its unit, its decimals, how many it wants
                    // and the thousands folded - as a plane's axis says them, through one function
                    axis_options_t words_said = {.unit = said.unit, .decimals = said.decimals, .ticks = {.target = said.ticks ? said.ticks : 3, .minimum_spacing = 0.28f, .si = said.si}};
                    uint32_t tick_count = _chart_axis_ticks(builder, flat, words_said, false, ticks, CHART_MAXIMUM_TICKS, scratch);
                    for (uint32_t index = 0; index < tick_count && out.count < capacity; index++)
                    {
                        if (!ticks[index].label)
                        {
                            continue;
                        }
                        _axis_word_t *word = &out.words[out.count++];
                        *word = {.text = ticks[index].label,
                                 .paragraph = pyco::text::layout(text, style, string(ticks[index].label), {}, scratch),
                                 .position = ticks[index].position,
                                 .axis = axis};
                        word->size = word->paragraph.size / points_scale;
                        widest = word->size.x > widest ? word->size.x : widest;
                        line = word->size.y > line ? word->size.y : line;
                        floor_labelled = floor_labelled || axis < 2;
                    }
                }
                if (said.label && out.count < capacity)
                {
                    _axis_word_t *word = &out.words[out.count++];
                    *word = {.text = said.label, .paragraph = pyco::text::layout(text, style, string(said.label), {}, scratch), .position = 0.5f, .axis = axis, .name = true};
                    word->size = word->paragraph.size / points_scale;
                    line = word->size.y > line ? word->size.y : line;
                    floor_named = floor_named || axis < 2;
                    upright_named = upright_named || axis == 2;
                    // z's name is lined up with its labels beside the box, so it is as wide as one
                    widest = axis == 2 && word->size.x > widest ? word->size.x : widest;
                }
            }
            float32_t below = floor_labelled ? CHART_AXIS_GAP + line + (floor_named ? CHART_NAME_GAP + line : 0.0f) : (floor_named ? CHART_AXIS_GAP + line : 0.0f);
            float32_t above = upright_named ? line * 1.5f + CHART_NAME_GAP : 0.0f;
            out.across = widest > 0.0f ? CHART_AXIS_GAP + widest : 0.0f;
            out.down = below > above ? below : above;
            return out;
        }

        uint32_t _chart3_axis_words(builder_t builder, const chart3_options_t &options, const chart3_t &chart, const char **texts, uint32_t *axes, bool *names, uint32_t capacity)
        {
            _axis_words_t words = _axis_words(builder, options, chart, allocator_temporary());
            uint32_t count = 0;
            for (uint32_t index = 0; words.words && index < words.count && count < capacity; index++, count++)
            {
                texts[count] = words.words[index].text;
                axes[count] = words.words[index].axis;
                names[count] = words.words[index].name;
            }
            return count;
        }

        // The rectangle the scene is projected into: the room, inset so the band the words need
        // stands outside the box's bounding circle - the circle every corner stays inside at every
        // angle - and so they fit at the camera's own distance however it is turned. A room with
        // band to spare is not inset at all: the camera's own fit leaves a margin for the corners of
        // a turning cube, and the words use it first. A room too small for its words keeps half its
        // scene and leaves out the words that do not fit.
        static rectangle_t _scene_fit(rectangle_t room, float32_t across, float32_t down)
        {
            constexpr float32_t BOUNDING = 0.8660254f; // the unit cube's half diagonal
            float32_t extent = room.width < room.height ? room.width : room.height;
            float32_t fitted = extent / 2.2f; // the camera's own: see _camera_basis
            float32_t beside = (room.width * 0.5f - across) / BOUNDING;
            float32_t under = (room.height * 0.5f - down) / BOUNDING;
            float32_t scene_scale = fitted;
            scene_scale = beside < scene_scale ? beside : scene_scale;
            scene_scale = under < scene_scale ? under : scene_scale;
            scene_scale = scene_scale < fitted * 0.5f ? fitted * 0.5f : scene_scale;
            float32_t inset = (extent - 2.2f * scene_scale) * 0.5f;
            return {room.x + inset, room.y + inset, room.width - inset * 2.0f, room.height - inset * 2.0f};
        }

        // An axis's edge as drawn: where a value along it is in the scene, and the way out of the box
        // on the screen - perpendicular to the drawn edge, away from the box's middle.
        struct _axis_edge_t
        {
            vector3_t from, to; // the edge's ends in the scene, where a label's position is 0 and 1
            vector2_t outward;  // a unit direction in the element's points
        };

        static _axis_edge_t _axis_edge(const _camera_basis_t &basis, vector3_t from, vector3_t to)
        {
            vector2_t start = _project(basis, from);
            vector2_t end = _project(basis, to);
            vector2_t away = (start + end) * 0.5f - _project(basis, {0.0f, 0.0f, 0.0f});
            vector2_t along = end - start;
            float32_t length = vector2_length(along);
            // an edge seen end on has no drawn direction, and out is then straight away from the middle
            vector2_t outward = length > 0.5f ? vector2_t{-along.y / length, along.x / length} : away;
            if (vector2_dot(outward, away) < 0.0f)
            {
                outward = -outward;
            }
            float32_t size = vector2_length(outward);
            return {from, to, size > 0.0f ? outward / size : vector2_t{0.0f, 1.0f}};
        }

        // how far a box of this half size reaches along a unit direction from its centre
        static float32_t _reach(vector2_t direction, vector2_t half) { return fabsf(direction.x) * half.x + fabsf(direction.y) * half.y; }

        static bool _words_overlap(rectangle_t a, rectangle_t b)
        {
            return a.x < b.x + b.width + AXIS_WORD_CLEARANCE && b.x < a.x + a.width + AXIS_WORD_CLEARANCE && a.y < b.y + b.height + AXIS_WORD_CLEARANCE &&
                   b.y < a.y + a.height + AXIS_WORD_CLEARANCE;
        }

        // The words placed around the box as the camera shows it, and drawn.
        static void _draw_axis_words(builder_t builder, render_buffer_t buffer, const _camera_basis_t &basis, color_t edge, _axis_words_t *axis_words, rectangle_t room)
        {
            if (!axis_words->words)
            {
                return;
            }
            const theme_t &tokens = theme(builder);
            color_t name_color = tokens.chart.axis_title.a > 0.0f ? tokens.chart.axis_title : tokens.text;
            // the sides of the box the eye is on, and the vertical edge at the box's left
            // silhouette: of the two corners neither nearest the eye nor furthest from it, the one
            // drawn further left
            float32_t near_x = basis.eye.x < 0.0f ? -0.5f : 0.5f;
            float32_t near_z = basis.eye.z < 0.0f ? -0.5f : 0.5f;
            vector3_t side_a = {near_x, -0.5f, -near_z};
            vector3_t side_b = {-near_x, -0.5f, near_z};
            vector3_t upright = _project(basis, side_a).x <= _project(basis, side_b).x ? side_a : side_b;
            const _axis_edge_t edges[3] = {
                _axis_edge(basis, {-0.5f, -0.5f, near_z}, {0.5f, -0.5f, near_z}),
                _axis_edge(basis, {near_x, -0.5f, -0.5f}, {near_x, -0.5f, 0.5f}),
                _axis_edge(basis, upright, {upright.x, 0.5f, upright.z}),
            };
            _axis_word_t *words = axis_words->words;
            uint32_t count = axis_words->count;

            // the labels first, so each name knows how far out its axis's labels reach
            float32_t reach[3] = {};
            for (uint32_t index = 0; index < count; index++)
            {
                _axis_word_t *word = &words[index];
                if (word->name)
                {
                    continue;
                }
                const _axis_edge_t &line = edges[word->axis];
                vector2_t half = word->size * 0.5f;
                float32_t step = CHART_AXIS_GAP + _reach(line.outward, half);
                vector2_t at = _project(basis, vector3_interpolate(line.from, line.to, word->position)) + line.outward * step;
                word->box = {at.x - half.x, at.y - half.y, word->size.x, word->size.y};
                float32_t far = step + _reach(line.outward, half);
                reach[word->axis] = far > reach[word->axis] ? far : reach[word->axis];
            }
            for (uint32_t index = 0; index < count; index++)
            {
                _axis_word_t *word = &words[index];
                if (!word->name)
                {
                    continue;
                }
                const _axis_edge_t &line = edges[word->axis];
                vector2_t half = word->size * 0.5f;
                if (word->axis == 2)
                {
                    // over the top of its edge, on its labels' side and lined up with them
                    vector2_t top = _project(basis, line.to);
                    vector2_t anchor = top + line.outward * CHART_AXIS_GAP;
                    float32_t x = line.outward.x <= 0.0f ? anchor.x - word->size.x : anchor.x;
                    word->box = {x, top.y - half.y - CHART_NAME_GAP - word->size.y, word->size.x, word->size.y};
                }
                else
                {
                    // beyond its labels at the middle of its edge
                    float32_t step = (reach[word->axis] > 0.0f ? reach[word->axis] + CHART_NAME_GAP : CHART_AXIS_GAP) + _reach(line.outward, half);
                    vector2_t at = _project(basis, vector3_interpolate(line.from, line.to, 0.5f)) + line.outward * step;
                    word->box = {at.x - half.x, at.y - half.y, word->size.x, word->size.y};
                }
            }

            // the names, then z's labels, then the floor's: each drawn where it overlaps nothing
            // drawn before it and is wholly inside the room
            static const int32_t ORDER[4] = {-1, 2, 0, 1}; // -1 is every name
            for (uint32_t sweep = 0; sweep < 4; sweep++)
            {
                for (uint32_t index = 0; index < count; index++)
                {
                    _axis_word_t *word = &words[index];
                    if (ORDER[sweep] < 0 ? !word->name : (word->name || word->axis != (uint32_t)ORDER[sweep]))
                    {
                        continue;
                    }
                    const rectangle_t &box = word->box;
                    bool clear = box.x >= room.x && box.y >= room.y && box.x + box.width <= room.x + room.width && box.y + box.height <= room.y + room.height;
                    for (uint32_t placed = 0; clear && placed < count; placed++)
                    {
                        clear = !words[placed].drawn || !_words_overlap(words[placed].box, box);
                    }
                    word->drawn = clear;
                    if (clear)
                    {
                        add_text(buffer, word->paragraph, {box.x, box.y}, solid(word->name ? name_color : edge));
                    }
                }
            }
        }

        void end_chart3(builder_t builder, chart3_t *chart)
        {
            if (!chart || !chart->_frame.active)
            {
                return;
            }
            _chart3_frame_t *frame = &chart->_frame;
            const chart3_options_t &options = frame->options;
            const theme_t &tokens = theme(builder);
            _chart_mark_t *marks = (_chart_mark_t *)frame->marks;

            element_result_t result = element_result(builder, frame->chart_id);
            rectangle_t solved = _chart_points(result.rectangle, result.scale); // by the scale it was solved at
            // the element's own space, in points, inside the box's padding - as the plane's frame is
            rectangle_t bounds = _chart_content(solved, options.box_options.padding, scale(builder));
            if (bounds.width < CHART3_MINIMUM_PLOT || bounds.height < CHART3_MINIMUM_PLOT)
            {
                end_box(builder);
                frame->active = false;
                return;
            }
            // the room under the title, which the legend takes its side of and the scene and its axes'
            // words are drawn in
            float32_t title_height = options.title ? font_size(builder) * 1.5f : 0.0f;
            rectangle_t room = {bounds.x, bounds.y + title_height, bounds.width, bounds.height - title_height};

            // The legend, the plane's own: an entry per labelled mark, which a click toggles. It was
            // read by nothing in space, so a chart of named marks said nothing of what its colors
            // meant. Its room is taken from the plot's side before the scene is placed in it.
            _legend_entry_t *entries = allocate_array<_legend_entry_t>(allocator_temporary(), frame->mark_count ? frame->mark_count : 1);
            uint32_t entry_count = 0;
            for (uint32_t index = 0; entries && index < frame->mark_count; index++)
            {
                if (marks[index].label)
                {
                    entries[entry_count++] = {marks[index].label, marks[index].color, marks[index].hidden, index};
                }
            }
            float32_t legend_line = font_size(builder) * 1.3f;
            float32_t legend_room = _legend_room(builder, options.legend, entries, entry_count, bounds, legend_line, room.height);
            rectangle_t legend_area = {};
            if (legend_room > 0.0f)
            {
                legend_area = _legend_area(options.legend, legend_room, bounds, room, room.y);
                switch (options.legend.side)
                {
                case side_t::right:
                    room.width -= legend_room;
                    break;
                case side_t::left:
                    room.x += legend_room;
                    room.width -= legend_room;
                    break;
                case side_t::above:
                    room.y += legend_room;
                    room.height -= legend_room;
                    break;
                case side_t::below:
                    room.height -= legend_room;
                    break;
                }
            }

            // the three scales, from every visible mark's extent
            float64_t x_low = 0.0, x_high = 1.0, y_low = 0.0, y_high = 1.0, z_low = 0.0, z_high = 1.0;
            bool any_x = false, any_y = false, any_z = false;
            for (uint32_t index = 0; index < frame->mark_count; index++)
            {
                _chart_mark_t *mark = &marks[index];
                if (!mark->has_extent || mark->hidden)
                {
                    continue;
                }
                x_low = !any_x || mark->x_minimum < x_low ? mark->x_minimum : x_low;
                x_high = !any_x || mark->x_maximum > x_high ? mark->x_maximum : x_high;
                y_low = !any_y || mark->y_minimum < y_low ? mark->y_minimum : y_low;
                y_high = !any_y || mark->y_maximum > y_high ? mark->y_maximum : y_high;
                z_low = !any_z || mark->derived_low < z_low ? mark->derived_low : z_low;
                z_high = !any_z || mark->derived_high > z_high ? mark->derived_high : z_high;
                any_x = any_y = any_z = true;
            }
            // the scales map into the unit cube, which is what the camera orbits and what keeps
            // the projection independent of the data's units
            chart->x = scale_linear(options.x.minimum != options.x.maximum ? options.x.minimum : x_low,
                                    options.x.minimum != options.x.maximum ? options.x.maximum : x_high, -0.5f, 0.5f);
            chart->y = scale_linear(options.y.minimum != options.y.maximum ? options.y.minimum : y_low,
                                    options.y.minimum != options.y.maximum ? options.y.maximum : y_high, -0.5f, 0.5f);
            chart->z = scale_linear(options.z.minimum != options.z.maximum ? options.z.minimum : z_low,
                                    options.z.minimum != options.z.maximum ? options.z.maximum : z_high, -0.5f, 0.5f);

            // what the axes say, measured before the scene is fitted so that it leaves them their band
            _axis_words_t words = _axis_words(builder, options, *chart, allocator_temporary());
            chart->plot = _scene_fit(room, words.across, words.down);
            _camera_basis_t basis = _camera_basis(chart->camera, chart->plot);
            render_buffer_t buffer = element_render(builder, element_t{frame->element});
            color_t edge = tokens.chart.axis.a > 0.0f ? tokens.chart.axis : tokens.border;
            color_t grid = tokens.chart.grid_minor.a > 0.0f ? tokens.chart.grid_minor : _fade(edge, 0.4f);
            clip_push(buffer, room);
            _draw_box(buffer, basis, edge, grid, options);
            for (uint32_t index = 0; index < frame->mark_count; index++)
            {
                if (marks[index].hidden)
                {
                    continue; // switched off from the legend
                }
                if (marks[index].kind == _mark_kind_t::custom)
                {
                    if (marks[index].draw)
                    {
                        ((chart3_draw_t)(void *)marks[index].draw)(marks[index].user_data, builder, chart, buffer);
                    }
                    continue;
                }
                _chart3_draw_mark(builder, chart, &marks[index], buffer, &basis);
            }
            _draw_axis_words(builder, buffer, basis, edge, &words, room);
            clip_pop(buffer);

            if (options.title)
            {
                // cut with an ellipsis at the chart's width, as the plane's title is: a long one ran
                // off the element's edge and was clipped mid-word
                pyco::text::text_style_t style = {};
                style.face = face(builder);
                style.pixel_size = font_size(builder) * 1.15f * scale(builder);
                pyco::text::paragraph_t paragraph =
                    pyco::text::layout(text_context(context(builder)), style, string(options.title),
                                       {.truncate = pyco::text::truncate_t::end, .width = bounds.width * scale(builder)}, allocator_temporary());
                add_text(buffer, paragraph, {bounds.x, bounds.y}, solid(tokens.chart.axis_title.a > 0.0f ? tokens.chart.axis_title : tokens.text));
            }
            if (legend_room > 0.0f)
            {
                _legend_declare(builder, options.legend, entries, entry_count, legend_area, {bounds.x, bounds.y}, legend_line, frame->mark_count, &chart->hidden_series, &chart->event);
            }
            end_box(builder);
            frame->active = false;
        }

        // shared with series3.cpp
        _camera_basis_t *_chart3_basis_of(void *pointer) { return (_camera_basis_t *)pointer; }
        vector2_t _chart3_project_with(const void *basis, vector3_t point) { return _project(*(const _camera_basis_t *)basis, point); }
        float32_t _chart3_depth_with(const void *basis, vector3_t point) { return _depth(*(const _camera_basis_t *)basis, point); }
        color_t _chart3_shade(color_t base, vector3_t normal, bool enabled) { return _shade(base, normal, enabled); }
        vector3_t _chart3_eye(const void *basis) { return ((const _camera_basis_t *)basis)->eye; }
    } // namespace ui
} // namespace pyco
