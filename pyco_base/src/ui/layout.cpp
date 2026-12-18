// layout.cpp - the ui core's layout solver: the passes over a root's
// derived walk - measure, fit widths, grow and shrink widths, wrap, fit heights, grow and
// shrink heights, place - each O(n) and without recursion; collapsing containers, scroll
// containers with their declared tracks, virtual containers as layout-time declarations,
// absolute children, transform roots, and floating roots placed against their anchors.
// Points come in on the box records; every number produced here is pixels. **Each element's
// points are its own**: a length is turned into pixels by the scale of the
// element whose box it is read from (`_element_t::scale`) - a child's extent at the child's, a
// parent's padding and gap at the parent's - so a subtree at a zoom is solved at it.

#include "internal.h"
#include <math.h> // floorf

namespace pyco
{
    namespace ui
    {
        constexpr float32_t UNCLIPPED = 1.0e9f; // the "no clip" rectangle inside a transform root, in local units
        constexpr float32_t EPSILON = 0.001f;   // fits / does not fit, in pixels

        struct _line_t // one line of a wrapping container
        {
            uint32_t count;         // children in it
            float32_t main;         // their extents plus the gaps between them, along the direction
            float32_t cross;        // the tallest child across it, stretched when the parent has room
            float32_t cross_offset; // where it sits across the content box, from the content origin
        };

        struct _solve_t // per element, for the root solve that covers it; in the frame arena
        {
            uint32_t layout_parent;                         // the nearest non-transparent ancestor within the root's tree; 0 for the root
            uint32_t first_child, last_child, next_sibling; // the flattened chain of layout children (flow and absolute), transparent elements skipped
            uint32_t first_line, line_count;                // a wrapping container's lines, in `lines`
            uint32_t line;                                  // a child's line inside a wrapping parent
            uint32_t transform_root;                        // the nearest transform root above (0 = none): local space, no snapping
            uint32_t solved_root;                           // the root whose solve covered this element (0 = not yet)
            float32_t intrinsic[2];                         // a leaf's measured size; a container's content-fit size
            float32_t measured_floor;                       // a measured leaf's own floor along x: a wrapping text's widest piece, its width when it cannot wrap or truncate
            float32_t floor[2];                             // what a row may shrink it to
            float32_t size[2];                              // the solved extent
            float32_t scrolled[2];                          // the ancestors' scroll offsets, summed: what turns a position in the root's space into
                                                            // one in the nearest scroll container's *content* space, which is the space an animated
                                                            // placement remembers - a container scrolling by 200 has not moved anything inside it
            float32_t natural[2];                           // `revealed` only (0 otherwise): the fit size the children are laid out and placed against,
                                                            // while `size` is the fraction of it the element occupies. Keeping the two apart is the whole
                                                            // mechanism: shrink and placement read this, so nothing inside is squashed or re-broken, and
                                                            // the parent reads `size`, so the room the element takes really does change
            float32_t position[2];                          // the solved top-left in its frame's grid (local inside a transform root), exact
            // **The pixel grid `position` is in** (_frame_root): 0 for the root's space - or a
            // transform root's local units - else the zoom root whose grid it is, and `origin`
            // where that grid's origin stands in the root's space, in whole pixels. A rectangle is
            // snapped in its grid and moved by `origin` when it is written.
            uint32_t frame;
            float32_t origin[2];
            float32_t base[2];          // an absolute child's: where an offset of 0 stands - its parent's content corner less its scroll - which an anchored box's answer is added to
            float32_t content[2];       // the children's extent from the content origin: what a scroll offset is clamped to
            float64_t offset[2];        // a scroll container's clamped offset this frame, pixels; float64_t so a virtual container's viewport keeps its exact position
            float64_t offset_points[2]; // the same offset in points, which is the **store's own number** while the clamp left it alone: what a virtual
                                        // container's callback is handed, since `offset / scale` is a round trip that is not the identity at a scale
                                        // that is not a power of two, and a view that adds the scroll applied since it was laid out read one ulp
                                        // of scroll on every frame nothing moved
            float64_t extent[2];        // a virtual container's whole content, pixels
            rectangle_t clip;
            alignment_t align_main, align_cross; // the box's alignments after the meaningless ones are read as start
            bool transparent, absolute, hidden, track, has_children, virtual_leaf, measured;
            bool scroll[2];
            // An anchored box and everything in it, until its function has placed it (box_t::anchor,
            // _run_anchors): its root's own pass leaves it, so nothing of it is placed, eased,
            // written or declared into on a place the frame has not finished deciding.
            bool deferred;
        };

        struct _layout_t // one frame's solve
        {
            _builder_t *builder;
            _context_t *state;
            list_t<_solve_t> solves;
            list_t<_line_t> lines;
            list_t<uint32_t> walk;  // scratch: a nested or floating root's subtree walk
            rectangle_t outer;      // the frame's root: what floating roots are clamped into
            uint32_t virtuals_done; // how many of the builder's virtual containers have declared their content
        };

        static const box_t DEFAULT_BOX = {}; // an element without a box: a root, a scope element

        // ---- helpers --------------------------------------------------------------------

        static _element_t *_element(_layout_t *layout, uint32_t index) { return &layout->builder->elements.data[index]; }
        static float32_t _scale(_layout_t *layout, uint32_t index) { return _element(layout, index)->scale; } // whose points: see the file's head
        static _solve_t *_solve(_layout_t *layout, uint32_t index) { return &layout->solves.data[index]; }
        // The extent the children are laid out and placed against, which is the element's own
        // size everywhere except a revealed one - where it is the natural fit size, so that
        // uncovering content is not the same thing as squashing it.
        static float32_t _laid_out(const _solve_t *solve, uint32_t axis) { return solve->natural[axis] > 0.0f ? solve->natural[axis] : solve->size[axis]; }
        static const box_t *_box(_layout_t *layout, uint32_t index)
        {
            const _element_t *element = _element(layout, index);
            return element->box ? &layout->builder->boxes.data[element->box] : &DEFAULT_BOX;
        }

        // The nearest zoom root above an element - a box whose zoom is not 1, which is a pixel grid
        // of its own - within the root its tree stands in, a layer beginning again at the window's;
        // 0 for none. A zoom root's own place is its parent's space, so it is not its own.
        static uint32_t _zoom_space(_layout_t *layout, uint32_t index)
        {
            for (uint32_t ancestor = _element(layout, index)->parent; ancestor; ancestor = _element(layout, ancestor)->parent)
            {
                const box_t *box = _box(layout, ancestor);
                if (box->zoom != 0.0f && _zoom_read(box->zoom) != 1.0f)
                {
                    return ancestor;
                }
                if (_element(layout, ancestor)->root == ancestor)
                {
                    return 0;
                }
            }
            return 0;
        }

        // **A zoom root is a pixel grid of its own**: its subtree is placed and
        // snapped from the grid's origin, and each rectangle in it moved by the origin's whole
        // pixels as it is written - so a whole-pixel move of anything above it moves everything in
        // it by those pixels, to the bit, every tie an edge's fraction meets decided as before.
        // Summed onto where the box stands, a float32 near a half rounds by the box's magnitude: a
        // node 25.2 pixels tall at x.3 was 25 or 26 by where the view stood. **The origin is where
        // the root is seen** (_shown): its snapped corner where that corner stands inside its clip,
        // and its clip's edge rounded to a whole pixel where it does not, per axis - so its
        // arithmetic is always at the window's magnitude. The clip is the intersection of every
        // clipping ancestor, so every scroll container on the path counts, a virtual one too. A
        // diagram's content stands a million pixels above its canvas, held to the reach so the bars
        // picture it, and from its corner a node on screen was placed in steps of a sixteenth of a
        // pixel; from the canvas's edge a view's origin stepped - the corner back by whole pixels,
        // the content on by as many - leaves the origin where it was. Not promised: a fractional
        // clip edge or move, and a root whose corner stands outside its clip moving under a fixed
        // clip - there the grid's positions step by whole pixels at the window's magnitude, as any
        // element's do outside a zoom root. Not at a zoom of 1, which is the code with no zoom in
        // it; not inside a transform root, which has no pixel grid; and not a transform root
        // itself, whose children are laid out in its local units.
        static bool _frame_root(_layout_t *layout, uint32_t index)
        {
            const box_t *box = _box(layout, index);
            return box->zoom != 0.0f && _zoom_read(box->zoom) != 1.0f && !_solve(layout, index)->transform_root && !(_element(layout, index)->flags & ELEMENT_TRANSFORM_ROOT);
        }

        // A zoom root's corner's distance above or left of the origin of its grid (_frame_root), in
        // whole pixels: from the corner in to its clip's rounded edge where the corner stands outside
        // its clip, 0 where it stands inside. Read where its children are placed, its corner snapped.
        static float32_t _shown(const _solve_t *solve, uint32_t axis)
        {
            float32_t edge = floorf((axis == 0 ? solve->clip.x : solve->clip.y) + 0.5f);
            return edge > solve->position[axis] ? edge - solve->position[axis] : 0.0f;
        }

        // What a zoom root is known by across frames, which its index is not: its id - or, an
        // anonymous box, its nearest named ancestor's folded with the ordinal of each element on the
        // way down, as the inspector names an anonymous element. Never 0, which is no zoom root. A
        // false change of it - an ordinal moved by a sibling come or gone - is harmless by
        // construction: crossing at the same scale to the same target carries every offset unchanged.
        // One step of FNV-1a over a 64-bit value, whose multiply wraps by design:
        // pyco_base/sanitizer/unsigned.ignore.in names this function, so the walk below - ordinals counted, links
        // followed - stays checked.
        static uint64_t _identity_fold(uint64_t identity, uint64_t value) { return (identity ^ value) * 1099511628211ull; }

        static uint64_t _space_identity(_layout_t *layout, uint32_t space)
        {
            uint64_t identity = 1469598103934665603ull; // FNV-1a's offset basis, folded a step at a time
            for (uint32_t at = space; at; at = _element(layout, at)->parent)
            {
                const _element_t *element = _element(layout, at);
                if (element->id || element->root == at)
                {
                    identity = _identity_fold(identity, element->id);
                    break;
                }
                uint32_t ordinal = 0;
                for (uint32_t sibling = _element(layout, element->parent)->first_child; sibling && sibling != at; sibling = _element(layout, sibling)->next_sibling)
                {
                    ordinal++;
                }
                identity = _identity_fold(identity, (uint64_t)(ordinal + 1));
            }
            return identity ? identity : 1;
        }

        // An absolute box placed by its function (box_t::anchor): the anchor is nothing on a box in
        // a flow, which the declaration said.
        static bool _anchored(_layout_t *layout, uint32_t index)
        {
            const box_t *box = _box(layout, index);
            return box->anchor.function && box->position == position_t::absolute;
        }

        static float32_t _length(length_t length, float32_t scale) { return length.set ? (length.device_pixels ? length.value : length.value * scale) : 0.0f; }
        static float32_t _padding_before(const box_t *box, uint32_t axis, float32_t scale) { return _length(axis == 0 ? box->padding.left : box->padding.top, scale); }
        static float32_t _padding_after(const box_t *box, uint32_t axis, float32_t scale) { return _length(axis == 0 ? box->padding.right : box->padding.bottom, scale); }
        static float32_t _padding(const box_t *box, uint32_t axis, float32_t scale) { return _padding_before(box, axis, scale) + _padding_after(box, axis, scale); }
        static extent_t _extent(const box_t *box, uint32_t axis) { return axis == 0 ? box->width : box->height; }
        static uint32_t _main_axis(const box_t *box) { return box->direction == direction_t::row ? 0 : 1; }
        static float32_t _snap(float32_t value) { return floorf(value + 0.5f); }

        bool scroll_track_shows(float32_t content, float32_t room)
        {
            if (!isfinite(content) || !isfinite(room))
            {
                return false; // nothing measured is nothing to scroll
            }
            return content > room + EPSILON;
        }
        static float32_t _non_negative(float32_t value) { return value > 0.0f ? value : 0.0f; }

        // An extent written in device pixels - fixed(pixels(1)), a hairline rule - is already in
        // the solver's units and never scales; every other extent is points.
        static float32_t _extent_scale(const extent_t &extent, float32_t scale) { return extent.device_pixels ? 1.0f : scale; }

        static float32_t _clamp_extent(float32_t value, const extent_t &extent, float32_t scale)
        {
            float32_t factor = _extent_scale(extent, scale);
            if (extent.minimum > 0.0f && value < extent.minimum * factor)
            {
                value = extent.minimum * factor;
            }
            if (extent.maximum > 0.0f && value > extent.maximum * factor)
            {
                value = extent.maximum * factor;
            }
            return _non_negative(value);
        }

        static rectangle_t _intersect(rectangle_t first, rectangle_t second)
        {
            float32_t left = maximum(first.x, second.x);
            float32_t top = maximum(first.y, second.y);
            float32_t right = minimum(first.x + first.width, second.x + second.width);
            float32_t bottom = minimum(first.y + first.height, second.y + second.height);
            return {left, top, _non_negative(right - left), _non_negative(bottom - top)};
        }

        static rectangle_t _snapped(float32_t x, float32_t y, float32_t width, float32_t height)
        {
            float32_t left = _snap(x);
            float32_t top = _snap(y);
            return {left, top, _non_negative(_snap(x + width) - left), _non_negative(_snap(y + height) - top)};
        }

        static bool _flow_child(const _solve_t *solve) { return !solve->absolute && !solve->hidden; }

        // A transform root's children are laid out in its local units: its content extent in
        // pixels divided by the transform's scale, and their extents times it on the way back.
        static float32_t _local_factor(const _element_t *element, const box_t *box, uint32_t axis)
        {
            if (!(element->flags & ELEMENT_TRANSFORM_ROOT) || !box->transform)
            {
                return 1.0f;
            }
            float32_t factor = axis == 0 ? box->transform->scale.x : box->transform->scale.y;
            return factor != 0.0f ? factor : 1.0f;
        }

        // The walk of one subtree, the same iteration as _derive_walks: a nested root (a virtual
        // container's content) or a floating root declared during the solve, whose tree the
        // frame's walk does not cover. A refused room abandons the frame, and the caller stops.
        static void _walk_subtree(_layout_t *layout, uint32_t root)
        {
            list_clear(&layout->walk);
            uint32_t node = root;
            for (;;)
            {
                if (!list_push(&layout->walk, node))
                {
                    _abandon(layout->builder, "the solve's walk");
                    return;
                }
                const _element_t *element = _element(layout, node);
                if (element->first_child)
                {
                    node = element->first_child;
                    continue;
                }
                while (node != root && !_element(layout, node)->next_sibling)
                {
                    node = _element(layout, node)->parent;
                }
                if (node == root)
                {
                    break;
                }
                node = _element(layout, node)->next_sibling;
            }
        }

        static _scroll_state_t *_scroll_state(_layout_t *layout, uint64_t id)
        {
            if (!id)
            {
                return nullptr;
            }
            const _state_entry_t *entry = map_get(&layout->state->share->store, _state_key_t{id, layout->state->scroll_kind.value, 0});
            return entry ? (_scroll_state_t *)entry->data : nullptr;
        }

        // ---- prepare --------------------------------------------------------------------
        // Forward: the flattened layout chains (a scope element's children lay out as its
        // parent's), transform roots, scroll containers, the alignments with their diagnostics.

        static void _prepare(_layout_t *layout, uint32_t root, const uint32_t *walk, uint32_t count)
        {
            if (layout->solves.length < layout->builder->elements.length && !list_resize(&layout->solves, layout->builder->elements.length))
            {
                _abandon(layout->builder, "the solve's records");
                return;
            }
            for (uint32_t walk_index = 0; walk_index < count; walk_index++)
            {
                uint32_t index = walk[walk_index];
                const _element_t *element = _element(layout, index);
                const box_t *box = _box(layout, index);
                _solve_t *solve = _solve(layout, index);
                *solve = {};
                solve->solved_root = root;
                solve->transparent = (element->flags & ELEMENT_SCOPE_ONLY) != 0;
                solve->track = (element->flags & (ELEMENT_TRACK_X | ELEMENT_TRACK_Y)) != 0;
                solve->virtual_leaf = (element->flags & ELEMENT_VIRTUAL) != 0;
                solve->absolute = solve->track || (element->box && box->position == position_t::absolute);
                if (index != root)
                {
                    uint32_t parent = element->parent;
                    const _solve_t *parent_solve = _solve(layout, parent);
                    solve->layout_parent = parent_solve->transparent ? parent_solve->layout_parent : parent;
                    solve->transform_root = (_element(layout, parent)->flags & ELEMENT_TRANSFORM_ROOT) ? parent : parent_solve->transform_root;
                    if (!solve->transparent)
                    {
                        _solve_t *owner = _solve(layout, solve->layout_parent);
                        if (owner->last_child)
                        {
                            _solve(layout, owner->last_child)->next_sibling = index;
                        }
                        else
                        {
                            owner->first_child = index;
                        }
                        owner->last_child = index;
                        owner->has_children = true;
                    }
                }
                if (!element->box)
                {
                    continue;
                }
                bool scroll_x = box->overflow == overflow_t::scroll || box->overflow == overflow_t::scroll_x;
                bool scroll_y = box->overflow == overflow_t::scroll || box->overflow == overflow_t::scroll_y;
                if ((scroll_x || scroll_y) && !element->id)
                {
                    _diagnose(layout->builder, diagnostic_kind_t::scroll_without_id, index, "scroll container \"%s\" has no id to keep its offset under; laid out as clip", element->name);
                    scroll_x = false;
                    scroll_y = false;
                }
                solve->scroll[0] = scroll_x;
                solve->scroll[1] = scroll_y;
                uint32_t main = _main_axis(box);
                alignment_t align_main = main == 0 ? box->align_x : box->align_y;
                alignment_t align_cross = main == 0 ? box->align_y : box->align_x;
                if (align_main == alignment_t::stretch)
                {
                    _diagnose(layout->builder, diagnostic_kind_t::meaningless_alignment, index, "\"%s\": stretch along a box's direction means nothing; read as start", element->name);
                    align_main = alignment_t::start;
                }
                if (align_cross == alignment_t::space_between || align_cross == alignment_t::space_around || align_cross == alignment_t::space_evenly)
                {
                    _diagnose(layout->builder, diagnostic_kind_t::meaningless_alignment, index, "\"%s\": space_* across a box's direction means nothing; read as start", element->name);
                    align_cross = alignment_t::start;
                }
                solve->align_main = align_main;
                solve->align_cross = align_cross;
            }
        }

        // ---- measure --------------------------------------------------------------------
        // Text leaves are shaped here, into the storage each reserved at declaration - on the
        // jobs workers when the context has them and the root has enough leaves, the workers
        // allocating nothing and sharing nothing but the faces' published tables - which gives
        // the fit width (the unwrapped text) and the floor: a wrapping text's widest unbreakable
        // piece, nothing for a truncating one, the width for one that can do neither. The
        // height pass breaks each leaf's lines against the width the solve produced. Custom
        // leaves are asked for their width before the walks and for their height once their
        // width is solved (main thread, both times).

        // **A worker's failure, handed to the main thread once**: error() is the thread's own, so what a
        // refused room or a bad style said on a worker - logged there, as it failed - would never reach the main thread's.
        // The first worker to fail copies its message, by a compare-and-swap; every failure counts; and the main thread
        // relays the message after the join, once.
        struct _measure_job_t
        {
            _layout_t *layout;
            const uint32_t *leaves; // element indices
            atomic_int32_t failed;
            atomic_int32_t told;
            char error[LOG_BUFFER_SIZE];
        };

        // False when the leaf could not be measured - a style with no face, or a refused room - which was said where it
        // failed; the leaf stays unmeasured and draws nothing this frame.
        static bool _measure_leaf(_layout_t *layout, uint32_t index)
        {
            _text_leaf_t *leaf = &layout->builder->texts.data[_element(layout, index)->text];
            if (leaf->refused)
            {
                return true; // its declaration was refused, and said there
            }
            pyco::text::_shaped_t shaped = {};
            if (!pyco::text::_shape_text(layout->state->text, leaf->style, leaf->text, leaf->glyphs, leaf->glyph_capacity, &shaped))
            {
                return false;
            }
            leaf->glyph_count = shaped.count;
            // Hanging is a **line's** rule - a wrapped line's width excludes the spaces at
            // its end so that alignment and the next line are right - and a leaf that does
            // not wrap has no line end to hang past: it is one inline box in a row, and its
            // box has to be as wide as what it draws or the element beside it starts
            // underneath the space between them. A date field's " " between the month and
            // the year is a whole element of exactly that kind.
            // And **a leaf of several lines is as wide as its widest**: either width is the
            // widest of the lines its hard breaks make of it, where it was the pen at the end
            // of the string - the last line's - and a two-line label was a box round its second
            // line, with the leaf beside it standing under its first.
            leaf->width = leaf->wrap != pyco::text::wrap_t::none ? shaped.width : shaped.advance_width;
            // **A leaf's fit is what it draws.** Held to fewer lines than its hard breaks make
            // of it, that is the lines it keeps - the mark the limit leaves on the last of
            // them with them - and nothing of the lines it drops; the shaped width is the widest
            // of *all* its hard lines, and the widest may be one of those the limit drops.
            if (leaf->maximum_lines > 0 && shaped.hard_lines > leaf->maximum_lines)
            {
                // Asked only with lines to drop and the context the shaping just took, so false is a refused room:
                // the leaf is refused, never measured at the width of every line it would draw.
                float32_t kept = 0.0f;
                if (!pyco::text::_limited_width(layout->state->text, leaf->style, leaf->text, leaf->glyphs, shaped.count, leaf->truncate, leaf->maximum_lines, &kept))
                {
                    return false;
                }
                leaf->width = kept;
            }
            leaf->minimum_width = shaped.minimum_width;
            leaf->minimum_grapheme_width = shaped.minimum_grapheme_width;
            leaf->break_opportunities = shaped.break_opportunities;
            leaf->measured = true;
            return true;
        }

        static void _measure_range(void *user_data, uint32_t begin, uint32_t end, uint32_t worker_index)
        {
            PYCO_UNUSED(worker_index);
            _measure_job_t *job = (_measure_job_t *)user_data;
            for (uint32_t leaf_index = begin; leaf_index < end; leaf_index++)
            {
                if (!_measure_leaf(job->layout, job->leaves[leaf_index]))
                {
                    atomic_add(&job->failed, 1);
                    if (atomic_compare_exchange(&job->told, 0, 1))
                    {
                        snprintf(job->error, sizeof(job->error), "%s", error()); // this worker's, logged as it failed
                    }
                }
            }
        }

        static void _measure_widths(_layout_t *layout, const uint32_t *walk, uint32_t count)
        {
            // The list's room for the whole walk first: refused, said, and every leaf measured here, in the walk's order
            // - so a refused list never leaves a leaf unmeasured.
            list_t<uint32_t> leaves = {};
            list_init(&leaves, allocator_temporary());
            bool listed = list_reserve(&leaves, count ? count : 1);
            if (!listed)
            {
                set_error("ui: the room to list %u element(s) for measuring was refused: measured on this thread", count);
                layout->builder->refused++;
            }
            for (uint32_t walk_index = 0; walk_index < count; walk_index++)
            {
                uint32_t index = walk[walk_index];
                const _element_t *element = _element(layout, index);
                if (element->text && !layout->builder->texts.data[element->text].measured)
                {
                    if (listed)
                    {
                        list_push(&leaves, index);
                    }
                    else
                    {
                        _measure_leaf(layout, index);
                    }
                }
            }
            bool parallel = leaves.length >= PARALLEL_MEASURE_MINIMUM && jobs::is_valid(layout->state->jobs);
            _inspector_phase(layout->state, &layout->state->inspector.open.layout); // the measure pass is timed apart from the rest of the solve
            if (parallel)
            {
                _measure_job_t job = {};
                job.layout = layout;
                job.leaves = leaves.data;
                jobs::parallel_for(layout->state->jobs, leaves.length, PARALLEL_MEASURE_BATCH, _measure_range, &job);
                if (atomic_load(&job.failed))
                {
                    relay_error(job.error);
                }
            }
            else
            {
                for (uint32_t leaf_index = 0; leaf_index < leaves.length; leaf_index++)
                {
                    _measure_leaf(layout, leaves.data[leaf_index]);
                }
            }
            _inspector_phase(layout->state, &layout->state->inspector.open.measure);
            _inspector_texts(layout->state, leaves.length, parallel ? leaves.length : 0);
            for (uint32_t walk_index = 0; walk_index < count; walk_index++)
            {
                uint32_t index = walk[walk_index];
                const _element_t *element = _element(layout, index);
                _solve_t *solve = _solve(layout, index);
                if (element->text)
                {
                    const _text_leaf_t *leaf = &layout->builder->texts.data[element->text];
                    if (!leaf->measured)
                    {
                        continue;
                    }
                    solve->intrinsic[0] = _non_negative(leaf->width);
                    solve->measured = true;
                    if (leaf->wrap != pyco::text::wrap_t::none)
                    {
                        // The floor is the mode's (`_breaks_per_grapheme`): a path under
                        // `word_then_character` held to a tooltip's sheet is broken inside it.
                        solve->measured_floor = _non_negative(pyco::text::_breaks_per_grapheme(leaf->wrap) ? leaf->minimum_grapheme_width : leaf->minimum_width);
                    }
                    else if (leaf->truncate == pyco::text::truncate_t::none)
                    {
                        solve->measured_floor = solve->intrinsic[0];
                    }
                    continue;
                }
                const box_t *box = _box(layout, index);
                if (!box->measure.measure)
                {
                    continue;
                }
                vector2_t result = box->measure.measure(box->measure.user_data, {axis_t::x, 0.0f, _scale(layout, index)});
                solve->intrinsic[0] = _non_negative(result.x);
                solve->measured = true;
            }
        }

        static void _measure_heights(_layout_t *layout, const uint32_t *walk, uint32_t count)
        {
            for (uint32_t walk_index = 0; walk_index < count; walk_index++)
            {
                uint32_t index = walk[walk_index];
                _solve_t *solve = _solve(layout, index);
                if (!solve->measured || solve->hidden)
                {
                    continue;
                }
                const _element_t *element = _element(layout, index);
                const box_t *box = _box(layout, index);
                if (element->text)
                {
                    _text_leaf_t *leaf = &layout->builder->texts.data[element->text];
                    float32_t available = _non_negative(solve->size[0] - _padding(box, 0, _scale(layout, index)));
                    pyco::text::layout_options_t options = {};
                    options.wrap = leaf->wrap;
                    options.truncate = leaf->truncate;
                    options.align = leaf->align;
                    options.maximum_lines = leaf->maximum_lines;
                    options.line_height = leaf->line_height;
                    // **The solved width is a bound, and it may be nothing.** A leaf that wraps or
                    // truncates is held to the room the solve gave it, and squeezed far enough
                    // that room is exactly 0 - which, handed over as a bare width, is the text
                    // module's word for "no width at all": a truncating label drawn whole across
                    // its neighbours, a wrapping paragraph laid out as one line. So the bound is
                    // *said* (`constrained`), and 0 is then the limit of small widths.
                    bool bounded = leaf->wrap != pyco::text::wrap_t::none || leaf->truncate != pyco::text::truncate_t::none;
                    options.width = bounded ? available : 0.0f;
                    options.constrained = bounded;
                    uint32_t line_capacity = (pyco::text::_breaks_per_grapheme(leaf->wrap) ? leaf->glyph_count : leaf->break_opportunities) + 2;
                    // A refused room - the lines here, or the break's scratch, said there - is a leaf of no line, which
                    // draws nothing this frame.
                    leaf->lines = allocate_array<pyco::text::line_t>(&layout->builder->allocator, line_capacity);
                    float32_t minimum = 0.0f;
                    uint32_t laid = 0;
                    if (!leaf->lines)
                    {
                        set_error("ui: the room for %u line(s) of a text was refused: it draws nothing this frame", line_capacity);
                        layout->builder->refused++;
                    }
                    else if (!pyco::text::_break_lines(layout->state->text, leaf->style, leaf->text, leaf->glyphs, &leaf->glyph_count, leaf->glyph_capacity, options, leaf->lines, line_capacity, &leaf->size, &minimum, &laid))
                    {
                        leaf->size = {};
                    }
                    leaf->line_count = laid;
                    solve->intrinsic[1] = _non_negative(leaf->size.y);
                    continue;
                }
                vector2_t result = box->measure.measure(box->measure.user_data, {axis_t::y, solve->size[0], _scale(layout, index)});
                solve->intrinsic[1] = _non_negative(result.y);
            }
        }

        // ---- fit ------------------------------------------------------------------------
        // Reverse: a leaf's fit extent is its intrinsic one, a container's the sum (along its
        // direction) or the maximum (across it) of its flow children's, plus gaps and padding.
        // Fixed children count as their extent, fit ones as what they came to, grow and percent
        // ones as their minimum, since the parent is not known yet. Absolute children and
        // floating roots contribute nothing. A container's floor is built the same way from
        // its children's floors, so shrink has a floor all the way down - a wrapping row's
        // floor is its widest child, since it can break.

        // `least` is a floor the root is held to, pixels, 0 for none: what a fit extent's minimum is,
        // said by the solve - a floating root no narrower than its anchor.
        static void _fit_pass(_layout_t *layout, uint32_t root, const uint32_t *walk, uint32_t count, uint32_t axis, bool imposed, float32_t imposed_size, float32_t least = 0.0f)
        {
            for (uint32_t walk_index = count; walk_index > 0; walk_index--)
            {
                uint32_t index = walk[walk_index - 1];
                _solve_t *solve = _solve(layout, index);
                if (solve->transparent || solve->hidden)
                {
                    continue;
                }
                const box_t *box = _box(layout, index);
                float32_t scale = _scale(layout, index);
                float32_t padding = _padding(box, axis, scale);
                float32_t content = 0.0f;
                float32_t content_floor = 0.0f;
                if (solve->has_children)
                {
                    uint32_t main = _main_axis(box);
                    float32_t gap = _length(box->gap, scale);
                    if (axis == main)
                    {
                        uint32_t visible = 0;
                        uint32_t kept = 0;
                        float32_t floor_sum = 0.0f;
                        float32_t floor_widest = 0.0f;
                        for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
                        {
                            const _solve_t *child_solve = _solve(layout, child);
                            if (!_flow_child(child_solve))
                            {
                                continue;
                            }
                            content += child_solve->size[axis];
                            // A collapsing container can give every child that may collapse
                            // away, so its floor is what is left when they have: the ones that
                            // may not. Without this a toolbar's folding command set has the
                            // floor of every command in it, the shrink never squeezes it, and
                            // the trailing group beside it is pushed out of the strip instead
                            // of the set folding into its overflow menu.
                            if (!box->collapse || _box(layout, child)->never_collapse)
                            {
                                floor_sum += child_solve->floor[axis];
                                floor_widest = maximum(floor_widest, child_solve->floor[axis]);
                                kept++;
                            }
                            visible++;
                        }
                        float32_t gaps = visible > 1 ? (float32_t)(visible - 1) * gap : 0.0f;
                        float32_t floor_gaps = kept > 1 ? (float32_t)(kept - 1) * gap : 0.0f;
                        content += gaps;
                        content_floor = box->wrap ? floor_widest : floor_sum + floor_gaps;
                    }
                    else if (box->wrap && solve->line_count)
                    {
                        // the lines were broken on the main axis: across it the container stacks them
                        for (uint32_t line_index = 0; line_index < solve->line_count; line_index++)
                        {
                            _line_t *line = &layout->lines.data[solve->first_line + line_index];
                            float32_t tallest = 0.0f;
                            float32_t tallest_floor = 0.0f;
                            uint32_t seen = 0;
                            for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
                            {
                                const _solve_t *child_solve = _solve(layout, child);
                                if (!_flow_child(child_solve) || child_solve->line != line_index)
                                {
                                    continue;
                                }
                                tallest = maximum(tallest, child_solve->size[axis]);
                                tallest_floor = maximum(tallest_floor, child_solve->floor[axis]);
                                seen++;
                            }
                            line->cross = tallest;
                            content += tallest + (line_index > 0 ? gap : 0.0f);
                            content_floor += tallest_floor + (line_index > 0 ? gap : 0.0f);
                            PYCO_UNUSED(seen);
                        }
                    }
                    else
                    {
                        for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
                        {
                            const _solve_t *child_solve = _solve(layout, child);
                            if (!_flow_child(child_solve))
                            {
                                continue;
                            }
                            content = maximum(content, child_solve->size[axis]);
                            content_floor = maximum(content_floor, child_solve->floor[axis]);
                        }
                    }
                }
                else if (solve->measured)
                {
                    content = solve->intrinsic[axis];
                    content_floor = axis == 0 ? solve->measured_floor : content;
                }
                float32_t factor = _local_factor(_element(layout, index), box, axis);
                content *= factor;
                content_floor *= factor;
                solve->intrinsic[axis] = content + padding;
                if (index == root && imposed)
                {
                    solve->size[axis] = imposed_size;
                    solve->floor[axis] = imposed_size;
                    continue;
                }
                extent_t extent = _extent(box, axis);
                switch (extent.kind)
                {
                case extent_kind_t::fixed:
                    solve->size[axis] = _non_negative(extent.value * _extent_scale(extent, scale));
                    solve->floor[axis] = solve->size[axis];
                    break;
                case extent_kind_t::grow:
                case extent_kind_t::percent:
                    solve->size[axis] = _non_negative(extent.minimum * _extent_scale(extent, scale));
                    solve->floor[axis] = solve->size[axis];
                    break;
                case extent_kind_t::revealed:
                {
                    // Sized as fit, then a fraction of that. The natural size is kept because the
                    // children have to go on being laid out against it: shrinking them to the
                    // revealed size is exactly the squash this extent exists to avoid, and
                    // re-breaking their text is the cost it exists to avoid paying.
                    //
                    // Only a height. A width decides line breaking, so a partial one re-breaks
                    // every paragraph inside it every frame and the words move; there is nothing
                    // to reveal, only something to reflow. Diagnosed and read as fit.
                    if (axis == 0)
                    {
                        _diagnose(layout->builder, diagnostic_kind_t::revealed_width, index,
                                  "\"%s\": a revealed() width would reflow its content rather than uncover it; laid out as fit", _element(layout, index)->name);
                        solve->size[axis] = _clamp_extent(content + padding, extent, scale);
                        solve->floor[axis] = minimum(_clamp_extent(content_floor + padding, extent, scale), solve->size[axis]);
                        break;
                    }
                    solve->natural[axis] = _non_negative(content + padding);
                    solve->size[axis] = _clamp_extent(solve->natural[axis] * clamp(extent.value, 0.0f, 1.0f), extent, scale);
                    solve->floor[axis] = solve->size[axis]; // as a fixed extent: what it is, is what it is
                    break;
                }
                case extent_kind_t::fit:
                default:
                    solve->size[axis] = _clamp_extent(content + padding, extent, scale);
                    solve->floor[axis] = minimum(_clamp_extent(content_floor + padding, extent, scale), solve->size[axis]);
                    break;
                }
                if (index == root && least > 0.0f)
                {
                    solve->size[axis] = maximum(solve->size[axis], least);
                    solve->floor[axis] = maximum(solve->floor[axis], least);
                }
            }
        }

        // ---- grow, shrink, collapse, wrap ------------------------------------------------

        // A child that folds with its collapsing parent (box_t::collapse_with_parent): one that
        // collapses itself and says so, in the flow - what the declaration checks and says.
        static bool _collapse_pooled(_layout_t *layout, uint32_t child)
        {
            const box_t *box = _box(layout, child);
            return box->collapse && box->collapse_with_parent;
        }

        // What such a child takes along the axis while its parent folds: what it holds - its
        // padding, its visible flow children and the gaps between them - counted again as they go.
        static float32_t _pooled_extent(_layout_t *layout, uint32_t child, uint32_t axis)
        {
            const box_t *box = _box(layout, child);
            float32_t scale = _scale(layout, child);
            float32_t total = _padding(box, axis, scale);
            uint32_t visible = 0;
            for (uint32_t inner = _solve(layout, child)->first_child; inner; inner = _solve(layout, inner)->next_sibling)
            {
                const _solve_t *inner_solve = _solve(layout, inner);
                if (_flow_child(inner_solve))
                {
                    total += inner_solve->size[axis];
                    visible++;
                }
            }
            return total + (visible > 1 ? (float32_t)(visible - 1) * _length(box->gap, scale) : 0.0f);
        }

        // The flow children of a collapsing container that do not fit are hidden, lowest
        // priority first and the last declared first among equals, until the rest fit; the
        // never_collapse ones are never candidates. **A child that folds with it**
        // is no candidate: its own flow children are, in the same order, standing where it
        // stands - so a bar's unselected tabs go before the app's controls beside them, and the
        // controls before the tab in front. Hidden subtrees are skipped by every later pass and
        // get empty rectangles.
        static void _collapse(_layout_t *layout, _solve_t *solve, uint32_t axis, float32_t available, float32_t gap)
        {
            for (;;)
            {
                float32_t total = 0.0f;
                uint32_t visible = 0;
                uint32_t victim = 0;
                uint32_t victim_priority = 0;
                for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
                {
                    const _solve_t *child_solve = _solve(layout, child);
                    if (!_flow_child(child_solve))
                    {
                        continue;
                    }
                    visible++;
                    bool pooled = _collapse_pooled(layout, child);
                    total += pooled ? _pooled_extent(layout, child, axis) : child_solve->size[axis];
                    // its candidates: the child itself, or what it holds where it folds with this one
                    uint32_t first = pooled ? child_solve->first_child : child;
                    for (uint32_t candidate = first; candidate; candidate = pooled ? _solve(layout, candidate)->next_sibling : 0)
                    {
                        const box_t *candidate_box = _box(layout, candidate);
                        if (!_flow_child(_solve(layout, candidate)) || candidate_box->never_collapse)
                        {
                            continue;
                        }
                        if (!victim || candidate_box->priority <= victim_priority)
                        {
                            victim = candidate;
                            victim_priority = candidate_box->priority;
                        }
                    }
                }
                if (visible > 1)
                {
                    total += (float32_t)(visible - 1) * gap;
                }
                if (total <= available + EPSILON || !victim)
                {
                    return;
                }
                _solve(layout, victim)->hidden = true;
            }
        }

        // Breaks a wrapping container's flow children into lines against its content extent.
        static void _assign_lines(_layout_t *layout, _solve_t *solve, uint32_t axis, float32_t available, float32_t gap)
        {
            solve->first_line = layout->lines.length;
            solve->line_count = 0;
            _line_t *line = nullptr;
            for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
            {
                _solve_t *child_solve = _solve(layout, child);
                if (!_flow_child(child_solve))
                {
                    continue;
                }
                float32_t extent = child_solve->size[axis];
                if (!line || (line->count > 0 && line->main + gap + extent > available + EPSILON))
                {
                    line = list_push_zeroed(&layout->lines);
                    if (!line)
                    {
                        _abandon(layout->builder, "a wrapping container's lines"); // the pass that asked stops
                        return;
                    }
                    solve->line_count++;
                }
                line->main += (line->count > 0 ? gap : 0.0f) + extent;
                line->cross = maximum(line->cross, child_solve->size[1 - axis]); // final for a wrapping column; a row's cross sizes come with the height passes, which set it again
                line->count++;
                child_solve->line = solve->line_count - 1;
            }
        }

        // One run of children along the direction - a container's, or one line of a wrapping
        // one: percent children resolve against the content extent, grow children share the free
        // room by weight (a child that hits its maximum drops out and the rest is redistributed,
        // bounded by the child count), and when the run overflows, fit children shrink toward
        // their floors in proportion to their slack; fixed children never move.
        // **A child that gave way to nothing**: marked `shrinks_first` and shrunk to no extent along its run.
        // It counts as absent from the run's gaps - none beside it, none in its placement - so what it gave up is the
        // whole of its room, the gap with it.
        static bool _given_way(_layout_t *layout, uint32_t child, uint32_t axis)
        {
            return _extent(_box(layout, child), axis).shrinks_first && _solve(layout, child)->size[axis] <= EPSILON;
        }

        // An overflowing run's `fit` children of one kind - those that shrink first, or the rest - shrunk toward their
        // floors in proportion to their slack, at most to the floors: what is left of the deficit comes back.
        static float32_t _shrink_run(_layout_t *layout, _solve_t *solve, uint32_t axis, float32_t deficit, uint32_t line, bool all_lines, bool first)
        {
            float32_t slack_sum = 0.0f;
            for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
            {
                const _solve_t *child_solve = _solve(layout, child);
                if (!_flow_child(child_solve) || (!all_lines && child_solve->line != line))
                {
                    continue;
                }
                extent_t extent = _extent(_box(layout, child), axis);
                if (extent.kind == extent_kind_t::fit && extent.shrinks_first == first)
                {
                    slack_sum += _non_negative(child_solve->size[axis] - child_solve->floor[axis]);
                }
            }
            if (slack_sum <= EPSILON)
            {
                return deficit;
            }
            float32_t fraction = minimum(deficit / slack_sum, 1.0f);
            for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
            {
                _solve_t *child_solve = _solve(layout, child);
                if (!_flow_child(child_solve) || (!all_lines && child_solve->line != line))
                {
                    continue;
                }
                extent_t extent = _extent(_box(layout, child), axis);
                if (extent.kind == extent_kind_t::fit && extent.shrinks_first == first)
                {
                    child_solve->size[axis] -= _non_negative(child_solve->size[axis] - child_solve->floor[axis]) * fraction;
                }
            }
            return _non_negative(deficit - slack_sum * fraction);
        }

        static void _flex_run(_layout_t *layout, _solve_t *solve, uint32_t axis, float32_t available, float32_t gap, uint32_t line, bool all_lines)
        {
            float32_t total = 0.0f;
            uint32_t visible = 0;
            for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
            {
                _solve_t *child_solve = _solve(layout, child);
                if (!_flow_child(child_solve) || (!all_lines && child_solve->line != line))
                {
                    continue;
                }
                extent_t extent = _extent(_box(layout, child), axis);
                if (extent.kind == extent_kind_t::percent)
                {
                    child_solve->size[axis] = _clamp_extent(available * extent.value, extent, _scale(layout, child));
                    child_solve->floor[axis] = child_solve->size[axis];
                }
                total += child_solve->size[axis];
                visible++;
            }
            if (visible > 1)
            {
                total += (float32_t)(visible - 1) * gap;
            }
            float32_t free = available - total;
            if (free > EPSILON)
            {
                for (uint32_t round = 0; round < visible; round++)
                {
                    float32_t weight_sum = 0.0f;
                    for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
                    {
                        const _solve_t *child_solve = _solve(layout, child);
                        if (!_flow_child(child_solve) || (!all_lines && child_solve->line != line))
                        {
                            continue;
                        }
                        extent_t extent = _extent(_box(layout, child), axis);
                        if (extent.kind == extent_kind_t::grow && (extent.maximum <= 0.0f || child_solve->size[axis] < extent.maximum * _extent_scale(extent, _scale(layout, child)) - EPSILON))
                        {
                            weight_sum += extent.value > 0.0f ? extent.value : 1.0f;
                        }
                    }
                    if (weight_sum <= 0.0f || free <= EPSILON)
                    {
                        break;
                    }
                    float32_t share = free;
                    bool clamped = false;
                    for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
                    {
                        _solve_t *child_solve = _solve(layout, child);
                        if (!_flow_child(child_solve) || (!all_lines && child_solve->line != line))
                        {
                            continue;
                        }
                        extent_t extent = _extent(_box(layout, child), axis);
                        float32_t scale = _scale(layout, child);
                        if (extent.kind != extent_kind_t::grow || (extent.maximum > 0.0f && child_solve->size[axis] >= extent.maximum * _extent_scale(extent, scale) - EPSILON))
                        {
                            continue;
                        }
                        float32_t weight = extent.value > 0.0f ? extent.value : 1.0f;
                        float32_t grown = child_solve->size[axis] + share * weight / weight_sum;
                        if (extent.maximum > 0.0f && grown > extent.maximum * _extent_scale(extent, scale))
                        {
                            grown = extent.maximum * _extent_scale(extent, scale);
                            clamped = true;
                        }
                        free -= grown - child_solve->size[axis];
                        child_solve->size[axis] = grown;
                    }
                    if (!clamped)
                    {
                        break;
                    }
                }
            }
            else if (free < -EPSILON)
            {
                // the children that give way first, each gone whole giving its gap back, then the rest for
                // what is left
                float32_t deficit = _shrink_run(layout, solve, axis, -free, line, all_lines, true);
                uint32_t gone = 0;
                for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
                {
                    const _solve_t *child_solve = _solve(layout, child);
                    if (_flow_child(child_solve) && (all_lines || child_solve->line == line) && _given_way(layout, child, axis))
                    {
                        gone++;
                    }
                }
                uint32_t staying = visible > gone ? visible - gone : 0;
                uint32_t gaps_back = (visible > 1 ? visible - 1 : 0) - (staying > 1 ? staying - 1 : 0);
                deficit = _non_negative(deficit - (float32_t)gaps_back * gap);
                if (deficit > EPSILON)
                {
                    _shrink_run(layout, solve, axis, deficit, line, all_lines, false);
                }
            }
        }

        // Forward: along its direction a container distributes its content extent over its
        // children (collapsing first, then per line when it wraps); across it every grow child
        // takes the content extent (its line's, in a wrapping container), stretch gives a fit
        // child the same, a fit child wider than it is held to it down to its floor (widths),
        // percent resolves; absolute children resolve against the content box.
        static void _distribute_pass(_layout_t *layout, uint32_t root, const uint32_t *walk, uint32_t count, uint32_t axis)
        {
            for (uint32_t walk_index = 0; walk_index < count; walk_index++)
            {
                uint32_t index = walk[walk_index];
                _solve_t *solve = _solve(layout, index);
                const _element_t *element = _element(layout, index);
                if (index != root && _solve(layout, element->parent)->hidden)
                {
                    solve->hidden = true; // a collapsed child's subtree goes with it
                }
                if (solve->hidden || solve->transparent || !solve->has_children)
                {
                    continue;
                }
                const box_t *box = _box(layout, index);
                float32_t scale = _scale(layout, index);
                float32_t content = _non_negative(_laid_out(solve, axis) - _padding(box, axis, scale)) / _local_factor(element, box, axis);
                uint32_t main = _main_axis(box);
                float32_t gap = _length(box->gap, scale);
                if (axis == main)
                {
                    if (box->collapse)
                    {
                        _collapse(layout, solve, axis, content, gap);
                    }
                    if (box->wrap)
                    {
                        _assign_lines(layout, solve, axis, content, gap);
                        if (layout->builder->abandoned)
                        {
                            return;
                        }
                        for (uint32_t line_index = 0; line_index < solve->line_count; line_index++)
                        {
                            _flex_run(layout, solve, axis, content, gap, line_index, false);
                        }
                    }
                    else
                    {
                        _flex_run(layout, solve, axis, content, gap, 0, true);
                    }
                }
                else
                {
                    bool by_line = box->wrap && solve->line_count > 0;
                    if (by_line)
                    {
                        float32_t stacked = 0.0f;
                        for (uint32_t line_index = 0; line_index < solve->line_count; line_index++)
                        {
                            stacked += layout->lines.data[solve->first_line + line_index].cross + (line_index > 0 ? gap : 0.0f);
                        }
                        if (solve->align_cross == alignment_t::stretch && content > stacked + EPSILON)
                        {
                            float32_t extra = (content - stacked) / (float32_t)solve->line_count;
                            for (uint32_t line_index = 0; line_index < solve->line_count; line_index++)
                            {
                                layout->lines.data[solve->first_line + line_index].cross += extra;
                            }
                        }
                    }
                    // **A fit child is held to its parent's width, down to its floor**: one wider
                    // than the room across a box is narrowed to the room, or to its floor where that is wider
                    // - a wrapping text wraps there, a truncating one is cut there, one that does neither
                    // keeps its width. Shrinking was the rule along a row alone, and across a box a capped
                    // tooltip's line, a column's truncating crumb and a field's name each drew past the box
                    // they were in. Widths only: a height has no range between its content and its floor to
                    // fall through. Not where the box scrolls or clips sideways, whose content is wider than
                    // it on purpose - read from its own field, since a revealed height clips and says
                    // nothing of its width.
                    bool held = axis == 0 && box->overflow != overflow_t::clip && box->overflow != overflow_t::scroll_x && box->overflow != overflow_t::scroll;
                    for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
                    {
                        _solve_t *child_solve = _solve(layout, child);
                        if (!_flow_child(child_solve))
                        {
                            continue;
                        }
                        float32_t available = by_line ? layout->lines.data[solve->first_line + child_solve->line].cross : content;
                        extent_t extent = _extent(_box(layout, child), axis);
                        float32_t child_scale = _scale(layout, child);
                        switch (extent.kind)
                        {
                        case extent_kind_t::grow:
                            child_solve->size[axis] = _clamp_extent(available, extent, child_scale);
                            break;
                        case extent_kind_t::percent:
                            child_solve->size[axis] = _clamp_extent(content * extent.value, extent, child_scale);
                            break;
                        case extent_kind_t::fit:
                            if (solve->align_cross == alignment_t::stretch)
                            {
                                child_solve->size[axis] = _clamp_extent(available, extent, child_scale);
                            }
                            else if (held && child_solve->size[axis] > available)
                            {
                                child_solve->size[axis] = maximum(child_solve->floor[axis], available);
                            }
                            break;
                        case extent_kind_t::fixed:
                        default:
                            break;
                        }
                    }
                }
                for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
                {
                    _solve_t *child_solve = _solve(layout, child);
                    if (!child_solve->absolute || child_solve->hidden || child_solve->track)
                    {
                        continue;
                    }
                    extent_t extent = _extent(_box(layout, child), axis);
                    if (extent.kind == extent_kind_t::grow)
                    {
                        child_solve->size[axis] = _clamp_extent(content, extent, _scale(layout, child));
                    }
                    else if (extent.kind == extent_kind_t::percent)
                    {
                        child_solve->size[axis] = _clamp_extent(content * extent.value, extent, _scale(layout, child));
                    }
                }
            }
        }

        // ---- place ----------------------------------------------------------------------

        static float32_t _run_start(alignment_t align, float32_t free, uint32_t visible, float32_t *spacing_extra)
        {
            *spacing_extra = 0.0f;
            switch (align)
            {
            case alignment_t::center:
                return free * 0.5f;
            case alignment_t::end:
                return free;
            case alignment_t::space_between:
                if (visible > 1 && free > 0.0f)
                {
                    *spacing_extra = free / (float32_t)(visible - 1);
                }
                return 0.0f;
            case alignment_t::space_around:
                if (visible > 0 && free > 0.0f)
                {
                    *spacing_extra = free / (float32_t)visible;
                    return *spacing_extra * 0.5f;
                }
                return 0.0f;
            case alignment_t::space_evenly:
                if (free > 0.0f)
                {
                    *spacing_extra = free / (float32_t)(visible + 1);
                    return *spacing_extra;
                }
                return 0.0f;
            case alignment_t::start:
            case alignment_t::stretch:
            default:
                return 0.0f;
            }
        }

        static float32_t _cross_start(alignment_t align, float32_t available, float32_t extent)
        {
            switch (align)
            {
            case alignment_t::center:
                return (available - extent) * 0.5f;
            case alignment_t::end:
                return available - extent;
            default:
                return 0.0f;
            }
        }

        // Forward: positions from padding, gap, alignment and distribution; scroll containers
        // subtract their clamped offset; absolute children from their offset; the tracks over
        // the far edges; clip rectangles intersected down the tree. Positions stay exact here -
        // a child is placed from its parent's exact origin, so a run of children never
        // accumulates rounding - and are snapped, edge by edge, when the results are written.
        static void _place_pass(_layout_t *layout, uint32_t root, const uint32_t *walk, uint32_t count, float32_t root_x, float32_t root_y, rectangle_t root_clip, bool virtual_root)
        {
            uint32_t deferring = 0; // the depth of an anchored box being left for its function, 0 none: the walk is a preorder, so its subtree is what follows it deeper
            for (uint32_t walk_index = 0; walk_index < count; walk_index++)
            {
                uint32_t index = walk[walk_index];
                _solve_t *solve = _solve(layout, index);
                const _element_t *element = _element(layout, index);
                if (deferring && element->depth > deferring)
                {
                    solve->deferred = true;
                    continue;
                }
                deferring = 0;
                if (solve->hidden)
                {
                    continue;
                }
                // The grid it is placed in: a tree's own root stands in the root's space, a
                // transform root's child in its local units, and anything else in its parent's
                // grid - or in its parent's own, where the parent is a zoom root. Asked of a
                // nested root too, whose solve its `_size_tree` has zeroed: its parent is placed.
                solve->frame = 0;
                solve->origin[0] = 0.0f;
                solve->origin[1] = 0.0f;
                if (element->root != index && !(_element(layout, element->parent)->flags & ELEMENT_TRANSFORM_ROOT))
                {
                    const _solve_t *parent_solve = _solve(layout, element->parent);
                    bool grid = _frame_root(layout, element->parent);
                    solve->frame = grid ? element->parent : parent_solve->frame;
                    solve->origin[0] = parent_solve->origin[0] + (grid ? parent_solve->position[0] + _shown(parent_solve, 0) : 0.0f); // whole pixels, all three
                    solve->origin[1] = parent_solve->origin[1] + (grid ? parent_solve->position[1] + _shown(parent_solve, 1) : 0.0f);
                }
                if (index == root)
                {
                    solve->position[0] = root_x; // in its grid: a nested root's caller hands its own place
                    solve->position[1] = root_y;
                    solve->clip = root_clip;
                }
                else
                {
                    uint32_t parent = element->parent;
                    const _solve_t *parent_solve = _solve(layout, parent);
                    const box_t *parent_box = _box(layout, parent);
                    // The parent's clip and its own rectangle in this element's grid: a zoom
                    // root's, its corner where it stands from its grid's origin (_shown) and its
                    // clip moved by the whole pixels that origin stands at.
                    rectangle_t parent_clip = parent_solve->clip;
                    float32_t parent_corner[2] = {parent_solve->position[0], parent_solve->position[1]};
                    if (solve->frame == parent && parent)
                    {
                        parent_clip.x -= parent_corner[0] + _shown(parent_solve, 0);
                        parent_clip.y -= parent_corner[1] + _shown(parent_solve, 1);
                        parent_corner[0] = -_shown(parent_solve, 0);
                        parent_corner[1] = -_shown(parent_solve, 1);
                    }
                    if (_element(layout, parent)->flags & ELEMENT_TRANSFORM_ROOT)
                    {
                        // a local space of its own: the clip chain restarts (the renderer applies the root's own clip in window space)
                        const transform_t *transform = parent_box->transform;
                        float32_t factor_x = transform && transform->scale.x != 0.0f ? transform->scale.x : 1.0f;
                        float32_t factor_y = transform && transform->scale.y != 0.0f ? transform->scale.y : 1.0f;
                        if (_box_overflow(parent_box) == overflow_t::visible)
                        {
                            solve->clip = {-UNCLIPPED, -UNCLIPPED, 2.0f * UNCLIPPED, 2.0f * UNCLIPPED};
                        }
                        else
                        {
                            // The parent's **own rectangle** in local units, which is what the
                            // branch below clips to in window space - padding is inside a clip
                            // everywhere else and must be here too. It was the *content* box
                            // (the size less the padding) at origin 0, which matched an origin
                            // that had forgotten its padding: with the origin corrected the two
                            // no longer agreed and the far padding's worth of content was cut
                            // off, which is a menu losing the bottom of its last row for the
                            // length of its entrance.
                            solve->clip = {0.0f, 0.0f, _non_negative(parent_solve->size[0]) / factor_x, _non_negative(parent_solve->size[1]) / factor_y};
                        }
                    }
                    else if (_box_overflow(parent_box) == overflow_t::visible && !parent_solve->virtual_leaf)
                    {
                        solve->clip = parent_clip;
                    }
                    else
                    {
                        solve->clip = _intersect(parent_clip, {parent_corner[0], parent_corner[1], parent_solve->size[0], parent_solve->size[1]});
                    }
                    if (_anchored(layout, index))
                    {
                        // **An anchored box is placed by its function**, once its
                        // root and the content of its virtual containers are placed: left here with
                        // its whole subtree - its clip, its parent's, kept for that pass - and placed
                        // there once, from its own corner, so nothing in it is placed, or eased, twice.
                        solve->deferred = true;
                        deferring = element->depth;
                        continue;
                    }
                }
                // The element eases into the place the solve just gave it, before its children are
                // placed from that place - so the whole subtree follows with nothing of its own to
                // do, the rectangle written for it is the one it is drawn at (which is what makes
                // the pointer hit where it is drawn), and its clip and its scroll extents are all
                // measured from the same number. A leaf gets it too, which is why this is above
                // the early-out below. **Asked once a frame of each element, by the pass of the
                // tree it stands in**: a virtual container is walked a second time as the root of
                // its own nested pass, at the position the first walk already eased it to - asked
                // again there, that position is taken for a place the solve gave, and the element
                // is retargeted at wherever it is drawn, every frame, and never arrives.
                if (element->id && _box(layout, index)->motion.enabled && !(virtual_root && index == root) && !_anchored(layout, index)) // an anchored box's place is its function's every frame: motion on it is nothing, said at its declaration
                {
                    // Remembered in the nearest zoom root's own points, from
                    // its origin as this pass placed it - snapped, and eased by its own placement
                    // in its parent's space - so a zoom that moves moves nothing inside it. In
                    // that root's grid its corner stands where _shown says; one it is no grid of -
                    // inside a transform root - stands where it is placed, as this element does.
                    float32_t space_origin[2] = {};
                    float32_t space_scale = 1.0f;
                    uint32_t space = _zoom_space(layout, index);
                    if (space)
                    {
                        const _solve_t *space_solve = _solve(layout, space);
                        bool grid = solve->frame == space;
                        space_origin[0] = (grid ? -_shown(space_solve, 0) : space_solve->origin[0] + space_solve->position[0]) + space_solve->scrolled[0];
                        space_origin[1] = (grid ? -_shown(space_solve, 1) : space_solve->origin[1] + space_solve->position[1]) + space_solve->scrolled[1];
                        space_scale = _scale(layout, space);
                    }
                    float32_t offset[2] = {};
                    _placement_offset(layout->state, element->id, _box(layout, index)->motion, solve->position, solve->scrolled, space ? _space_identity(layout, space) : 0,
                                      space_origin, space_scale, offset);
                    solve->position[0] += offset[0];
                    solve->position[1] += offset[1];
                }
                const box_t *box = _box(layout, index);
                // **A zoom root stands on a whole pixel** of its parent's grid,
                // as a window does, after its placement has eased it - and is the corner its own
                // grid is measured from (_frame_root). Not at a zoom of 1, which is the code with
                // no zoom in it, and not inside a transform root, which has no pixel grid.
                if (box->zoom != 0.0f && _zoom_read(box->zoom) != 1.0f && !solve->transform_root)
                {
                    solve->position[0] = _snap(solve->position[0]);
                    solve->position[1] = _snap(solve->position[1]);
                }
                if (solve->transparent || (!solve->has_children && !solve->virtual_leaf))
                {
                    continue; // a virtual container with nothing declared yet still needs its offset for the viewport
                }

                float32_t scale = _scale(layout, index);
                float32_t bar = layout->state->scrollbar_width * scale; // the container's own: its tracks are its frame
                bool transform_root = (element->flags & ELEMENT_TRANSFORM_ROOT) != 0;
                bool grid = _frame_root(layout, index); // its children are in its own grid, its corner where _shown stands it from the origin
                float32_t corner[2] = {grid ? -_shown(solve, 0) : solve->position[0], grid ? -_shown(solve, 1) : solve->position[1]};
                float32_t origin[2];
                float32_t content[2];
                for (uint32_t axis = 0; axis < 2; axis++)
                {
                    // The padded content corner, and inside a transform root that is the same
                    // sentence in local units: the root's own corner is 0 there rather than its
                    // solved position, but the padding is still in front of its children and has
                    // to be divided by the scale like every other length here. It was once a bare 0,
                    // so a padded transform root laid its children flush
                    // against its top-left corner and its content overflowed the far padding by
                    // exactly the near one - the content *extent* below has always subtracted
                    // the padding, which is what made the two disagree. Invisible while a
                    // transform root was a thing an app declared for a canvas, and reported the
                    // moment a popup became one for the length of its entrance:
                    // a menu's rows sat in its corner and snapped into place as it settled.
                    origin[axis] = transform_root ? _padding_before(box, axis, scale) / _local_factor(element, box, axis)
                                                  : corner[axis] + _padding_before(box, axis, scale);
                    content[axis] = _non_negative(_laid_out(solve, axis) - _padding(box, axis, scale));
                }
                if (transform_root)
                {
                    content[0] /= _local_factor(element, box, 0);
                    content[1] /= _local_factor(element, box, 1);
                }
                // The element's **own** rectangle in the same space, which is what the scrollbar
                // tracks are placed on. A scrollbar is part of a container's frame and not part
                // of what the container holds, so it belongs at the container's edge as it does
                // in every desktop application - padding says "keep my *content* off my edges"
                // and must not drag the bar inwards with it. Placing the tracks from `origin` and
                // `content` (which it once did) was the same arithmetic the children
                // are placed with, so a padded page put its scrollbar a padding's width inside
                // the window, and - worse - a full-width scrolling child of it then ended exactly
                // where the parent's track began and the two thumbs were drawn on the same strip.
                float32_t frame_origin[2];
                float32_t frame_size[2];
                for (uint32_t axis = 0; axis < 2; axis++)
                {
                    float32_t factor = transform_root ? _local_factor(element, box, axis) : 1.0f;
                    frame_origin[axis] = origin[axis] - _padding_before(box, axis, scale) / factor;
                    frame_size[axis] = content[axis] + _padding(box, axis, scale) / factor;
                }
                uint32_t main = _main_axis(box);
                uint32_t cross = 1 - main;
                float32_t gap = _length(box->gap, scale);

                // the children's extent, for the scroll clamp
                float32_t extent_main = 0.0f;
                float32_t extent_cross = 0.0f;
                uint32_t visible = 0;
                for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
                {
                    const _solve_t *child_solve = _solve(layout, child);
                    if (child_solve->hidden || child_solve->track)
                    {
                        continue;
                    }
                    if (child_solve->absolute)
                    {
                        if (_anchored(layout, child))
                        {
                            continue; // placed after the extents are known: a scroll extent that moved with it would move what its place is read through
                        }
                        const box_t *child_box = _box(layout, child);
                        float32_t child_scale = _scale(layout, child); // an offset is the child's own number
                        solve->content[0] = maximum(solve->content[0], child_box->offset.x * child_scale + child_solve->size[0]);
                        solve->content[1] = maximum(solve->content[1], child_box->offset.y * child_scale + child_solve->size[1]);
                        continue;
                    }
                    extent_main += child_solve->size[main];
                    extent_cross = maximum(extent_cross, child_solve->size[cross]);
                    visible++;
                }
                if (box->wrap && solve->line_count)
                {
                    extent_main = 0.0f;
                    extent_cross = 0.0f;
                    for (uint32_t line_index = 0; line_index < solve->line_count; line_index++)
                    {
                        const _line_t *line = &layout->lines.data[solve->first_line + line_index];
                        extent_main = maximum(extent_main, line->main);
                        extent_cross += line->cross + (line_index > 0 ? gap : 0.0f);
                    }
                }
                else if (visible > 1)
                {
                    extent_main += (float32_t)(visible - 1) * gap;
                }
                solve->content[main] = maximum(solve->content[main], extent_main);
                solve->content[cross] = maximum(solve->content[cross], extent_cross);
                if (solve->virtual_leaf)
                {
                    const _virtual_t *record = nullptr;
                    for (uint32_t virtual_index = 0; virtual_index < layout->builder->virtuals.length; virtual_index++)
                    {
                        if (layout->builder->virtuals.data[virtual_index].element == index)
                        {
                            record = &layout->builder->virtuals.data[virtual_index];
                        }
                    }
                    if (record)
                    {
                        solve->extent[0] = record->content.content_width * (float64_t)scale;
                        solve->extent[1] = record->content.content_height * (float64_t)scale;
                        solve->content[0] = (float32_t)solve->extent[0];
                        solve->content[1] = (float32_t)solve->extent[1];
                    }
                }

                // The scroll offset, clamped to what there is to scroll - **and the clamped value
                // put back**, because the store holds the container's position and this is the
                // only place that knows which positions exist. Left unwritten the store goes on
                // holding whatever it was last driven to however much the content shrank, and
                // `scroll_offset` - documented as the container's position - answers a place the
                // content does not have, for ever: a view scrolled right and then wrapped reported
                // 575 against 520 of content. Nothing on screen was wrong, since the placement
                // below uses the clamped number; everything that *reads* the offset and reasons
                // about it was being told something false, and each such reader was left to clamp
                // for itself (`_visible_window` still does, because its offset is a frame old as
                // well - a different problem with the same shape).
                //
                // **Only when the clamp actually moved it**, and that condition is load-bearing
                // twice. The store is in points and the clamp is in pixels, so writing back
                // unconditionally round-trips every offset through `x scale / scale` every frame
                // and drifts on a Retina display; with the condition an in-range offset is never
                // rewritten and stays bit-identical for ever. And the correction then happens on
                // the one frame the content shrank rather than on all of them.
                //
                // Live, not through `write_state`: an offset is the container's position and not
                // declaration state, which is the same door the wheel and `set_scroll_offset`
                // already go through.
                //
                // **Asked once a frame of each container, by the pass of the tree it stands in**, as its motion is
                // above. A virtual container is walked a second time as the root of its own nested pass, after `declare`
                // returned, and that pass knows no newer extent than the one its parent's pass has just clamped and
                // written back against: its own clamp could only undo what `declare` asked since. A view that learns
                // its content's extent while declaring it - prose wrapped at the width it is handed - and asks a place
                // past the extent it was declared with lost the place there, in the frame it asked it, before the next
                // frame could declare the extent that holds it. So the nested pass leaves the store alone: the ask stands,
                // and the next frame's parent pass judges it against that frame's extent - placing it, or clamping it then
                // and writing that back. The root is placed unscrolled there anyway (`own_root`, below).
                bool own_root = virtual_root && index == root;
                _scroll_state_t *scroll = (solve->scroll[0] || solve->scroll[1]) && !own_root ? _scroll_state(layout, element->id) : nullptr;
                float64_t limit_points[2] = {0.0, 0.0};
                for (uint32_t axis = 0; axis < 2; axis++)
                {
                    solve->offset[axis] = 0.0;
                    solve->offset_points[axis] = 0.0;
                    if (!solve->scroll[axis])
                    {
                        continue;
                    }
                    float64_t whole = solve->virtual_leaf ? solve->extent[axis] : (float64_t)solve->content[axis];
                    float64_t limit = maximum(0.0, whole - (float64_t)content[axis]);
                    limit_points[axis] = limit / (float64_t)scale; // where the content ends, whether or not anything has scrolled it yet
                    if (!scroll)
                    {
                        continue;
                    }
                    float64_t offset = axis == 0 ? scroll->x : scroll->y;
                    float64_t wanted = offset * (float64_t)scale;
                    solve->offset[axis] = clamp(wanted, 0.0, limit);
                    solve->offset_points[axis] = offset;
                    // Never in a frame that met a refusal: its content may be short by a text not laid out,
                    // and the store's position would be clamped to an extent the next frame does not have. The frame
                    // places by the clamped number all the same.
                    if (solve->offset[axis] != wanted && !_frame_refused(layout->builder))
                    {
                        (axis == 0 ? scroll->x : scroll->y) = solve->offset[axis] / (float64_t)scale;
                        solve->offset_points[axis] = axis == 0 ? scroll->x : scroll->y; // the corrected number, as the store now holds it
                    }
                }
                // **The virtual container's own pass reads the flag for its root alone**: that root's content
                // was declared against its viewport, so it is placed unscrolled and its result is the pass it stands in -
                // its parent's, or the frame's. A scroll container inside the content (a code block in a rendered view)
                // scrolls and is told its result as anywhere; a virtual container nested in the content is that pass's
                // leaf, given its result there as a top-level one is in the frame's, its own content not yet declared.
                float32_t scroll_x = own_root ? 0.0f : (float32_t)solve->offset[0];
                float32_t scroll_y = own_root ? 0.0f : (float32_t)solve->offset[1];
                if ((solve->scroll[0] || solve->scroll[1]) && !own_root)
                {
                    // what the thumbs (emission) and the wheel read: the whole content, the viewport, the offset in effect
                    _scroll_result_t result = {};
                    result.element = index;
                    result.content[0] = solve->content[0];
                    result.content[1] = solve->content[1];
                    result.viewport[0] = content[0];
                    result.viewport[1] = content[1];
                    result.offset[0] = (float32_t)solve->offset[0];
                    result.offset[1] = (float32_t)solve->offset[1];
                    result.offset_points[0] = solve->offset_points[0]; // the store's number, never `offset / scale` - see _solve_t::offset_points
                    result.offset_points[1] = solve->offset_points[1];
                    result.limit_points[0] = limit_points[0]; // the solve's own limit: see _scroll_result_t::limit_points
                    result.limit_points[1] = limit_points[1];
                    if (!list_push(&layout->builder->scrolls, result))
                    {
                        _abandon(layout->builder, "a scroll container's record"); // what the thumbs and the wheel read: the placement stops
                        return;
                    }
                }

                // flow children: one run, or one per line
                uint32_t line_count = box->wrap && solve->line_count ? solve->line_count : 1;
                float32_t cross_cursor = 0.0f;
                if (line_count > 1 || (box->wrap && solve->line_count))
                {
                    float32_t stacked = 0.0f;
                    for (uint32_t line_index = 0; line_index < solve->line_count; line_index++)
                    {
                        stacked += layout->lines.data[solve->first_line + line_index].cross + (line_index > 0 ? gap : 0.0f);
                    }
                    cross_cursor = _cross_start(solve->align_cross, content[cross], stacked);
                }
                for (uint32_t line_index = 0; line_index < line_count; line_index++)
                {
                    bool by_line = box->wrap && solve->line_count > 0;
                    _line_t *line = by_line ? &layout->lines.data[solve->first_line + line_index] : nullptr;
                    float32_t run = 0.0f;
                    uint32_t run_count = 0;
                    for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
                    {
                        const _solve_t *child_solve = _solve(layout, child);
                        if (!_flow_child(child_solve) || (by_line && child_solve->line != line_index) || _given_way(layout, child, main))
                        {
                            continue; // one that gave way to nothing takes no gap
                        }
                        run += child_solve->size[main];
                        run_count++;
                    }
                    if (run_count > 1)
                    {
                        run += (float32_t)(run_count - 1) * gap;
                    }
                    if (line)
                    {
                        line->main = run;
                        line->cross_offset = cross_cursor;
                    }
                    float32_t spacing_extra = 0.0f;
                    float32_t cursor = _run_start(solve->align_main, content[main] - run, run_count, &spacing_extra);
                    float32_t line_cross = line ? line->cross : content[cross];
                    for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
                    {
                        _solve_t *child_solve = _solve(layout, child);
                        if (!_flow_child(child_solve) || (by_line && child_solve->line != line_index))
                        {
                            continue;
                        }
                        float32_t along = origin[main] + cursor;
                        float32_t across = origin[cross] + cross_cursor + _cross_start(solve->align_cross, line_cross, child_solve->size[cross]);
                        child_solve->position[main] = along - (main == 0 ? scroll_x : scroll_y);
                        child_solve->position[cross] = across - (cross == 0 ? scroll_x : scroll_y);
                        child_solve->scrolled[0] = solve->scrolled[0] + scroll_x;
                        child_solve->scrolled[1] = solve->scrolled[1] + scroll_y;
                        if (!_given_way(layout, child, main))
                        {
                            cursor += child_solve->size[main] + gap + spacing_extra;
                        }
                    }
                    if (line)
                    {
                        cross_cursor += line->cross + gap;
                    }
                }

                // absolute children and the tracks
                for (uint32_t child = solve->first_child; child; child = _solve(layout, child)->next_sibling)
                {
                    _solve_t *child_solve = _solve(layout, child);
                    if (!child_solve->absolute || child_solve->hidden)
                    {
                        continue;
                    }
                    const _element_t *child_element = _element(layout, child);
                    // Whether a track shows is still about the **content**: what is inside
                    // against the room there is for it. Only where it is drawn is the frame's.
                    if (child_element->flags & ELEMENT_TRACK_Y)
                    {
                        child_solve->hidden = !scroll_track_shows(solve->content[1], content[1]);
                        child_solve->size[0] = bar;
                        child_solve->size[1] = frame_size[1];
                        child_solve->position[0] = frame_origin[0] + frame_size[0] - bar;
                        child_solve->position[1] = frame_origin[1];
                        continue;
                    }
                    if (child_element->flags & ELEMENT_TRACK_X)
                    {
                        child_solve->hidden = !scroll_track_shows(solve->content[0], content[0]);
                        child_solve->size[0] = frame_size[0];
                        child_solve->size[1] = bar;
                        child_solve->position[0] = frame_origin[0];
                        child_solve->position[1] = frame_origin[1] + frame_size[1] - bar;
                        continue;
                    }
                    const box_t *child_box = _box(layout, child);
                    float32_t child_scale = _scale(layout, child);
                    child_solve->base[0] = origin[0] - scroll_x;
                    child_solve->base[1] = origin[1] - scroll_y;
                    child_solve->position[0] = child_solve->base[0] + child_box->offset.x * child_scale;
                    child_solve->position[1] = child_solve->base[1] + child_box->offset.y * child_scale;
                    child_solve->scrolled[0] = solve->scrolled[0] + scroll_x;
                    child_solve->scrolled[1] = solve->scrolled[1] + scroll_y;
                }
            }
        }

        // A scope element has no layout of its own: its rectangle is the union of its
        // children's, once they are placed by its parent (reverse, so nested ones are known).
        static void _union_transparent(_layout_t *layout, const uint32_t *walk, uint32_t count)
        {
            for (uint32_t walk_index = count; walk_index > 0; walk_index--)
            {
                uint32_t index = walk[walk_index - 1];
                _solve_t *solve = _solve(layout, index);
                if (!solve->transparent || solve->hidden || solve->deferred)
                {
                    continue;
                }
                const _element_t *element = _element(layout, index);
                bool any = false;
                float32_t left = 0.0f;
                float32_t top = 0.0f;
                float32_t right = 0.0f;
                float32_t bottom = 0.0f;
                for (uint32_t child = element->first_child; child; child = _element(layout, child)->next_sibling)
                {
                    const _solve_t *child_solve = _solve(layout, child);
                    if (child_solve->hidden)
                    {
                        continue;
                    }
                    if (!any)
                    {
                        left = child_solve->position[0];
                        top = child_solve->position[1];
                        right = left + child_solve->size[0];
                        bottom = top + child_solve->size[1];
                        any = true;
                        continue;
                    }
                    left = minimum(left, child_solve->position[0]);
                    top = minimum(top, child_solve->position[1]);
                    right = maximum(right, child_solve->position[0] + child_solve->size[0]);
                    bottom = maximum(bottom, child_solve->position[1] + child_solve->size[1]);
                }
                if (!any)
                {
                    const _solve_t *owner = _solve(layout, solve->layout_parent ? solve->layout_parent : index);
                    left = owner->position[0];
                    top = owner->position[1];
                    right = left;
                    bottom = top;
                }
                solve->position[0] = left;
                solve->position[1] = top;
                solve->size[0] = right - left;
                solve->size[1] = bottom - top;
            }
        }

        // Snapping happens here, once: edges, never sizes, so two adjacent boxes never open a
        // seam; in a zoom root's grid (_frame_root) and not in the root's space; off inside a
        // transform root, which has no pixel grid of its own.
        static void _write_results(_layout_t *layout, const uint32_t *walk, uint32_t count)
        {
            for (uint32_t walk_index = 0; walk_index < count; walk_index++)
            {
                uint32_t index = walk[walk_index];
                const _solve_t *solve = _solve(layout, index);
                _element_t *element = _element(layout, index);
                element->hidden = solve->hidden;
                if (solve->hidden)
                {
                    element->rectangle = {};
                    element->clip = {};
                    element->solved = true;
                    continue;
                }
                if (solve->deferred)
                {
                    continue; // an anchored box's, written once its function has placed it
                }
                element->solved = true;
                if (solve->transform_root)
                {
                    element->rectangle = {solve->position[0], solve->position[1], solve->size[0], solve->size[1]};
                    element->clip = solve->clip;
                }
                else if (solve->frame)
                {
                    // in a zoom root's grid: snapped there, then moved by its corner's whole pixels
                    element->rectangle = _snapped(solve->position[0], solve->position[1], solve->size[0], solve->size[1]);
                    element->clip = _snapped(solve->clip.x, solve->clip.y, solve->clip.width, solve->clip.height);
                    element->rectangle.x += solve->origin[0];
                    element->rectangle.y += solve->origin[1];
                    element->clip.x += solve->origin[0];
                    element->clip.y += solve->origin[1];
                }
                else
                {
                    element->rectangle = _snapped(solve->position[0], solve->position[1], solve->size[0], solve->size[1]);
                    element->clip = _snapped(solve->clip.x, solve->clip.y, solve->clip.width, solve->clip.height);
                }
                PYCO_ASSERT(element->rectangle.width >= 0.0f && element->rectangle.height >= 0.0f);
                PYCO_ASSERT(element->rectangle.width == element->rectangle.width && element->rectangle.height == element->rectangle.height); // not NaN
            }
        }

        // ---- roots ----------------------------------------------------------------------

        // Passes 0 to 5 over one root's tree: everything but the placement, so a floating
        // root's natural size is known before its position is decided.
        // `least` is the root's floor on each axis, pixels (0 = none), applied in the one solve: a
        // text leaf's lines are cut in place where they are broken, so a second solve at another
        // width cannot bring back what the first cut.
        static void _size_tree(_layout_t *layout, uint32_t root, const uint32_t *walk, uint32_t count, bool impose_width, float32_t width, bool impose_height, float32_t height, const float32_t *least = nullptr)
        {
            list_clear(&layout->lines);
            _prepare(layout, root, walk, count);
            if (layout->builder->abandoned)
            {
                return; // its records refused: nothing of the tree is solved
            }
            _measure_widths(layout, walk, count);
            _fit_pass(layout, root, walk, count, 0, impose_width, width, least ? least[0] : 0.0f);
            _distribute_pass(layout, root, walk, count, 0);
            if (layout->builder->abandoned)
            {
                return; // a wrapping container's lines refused
            }
            _measure_heights(layout, walk, count);
            _fit_pass(layout, root, walk, count, 1, impose_height, height, least ? least[1] : 0.0f);
            _distribute_pass(layout, root, walk, count, 1);
        }

        static void _finish_tree(_layout_t *layout, uint32_t root, const uint32_t *walk, uint32_t count, float32_t root_x, float32_t root_y, rectangle_t root_clip, bool virtual_root)
        {
            _place_pass(layout, root, walk, count, root_x, root_y, root_clip, virtual_root);
            if (layout->builder->abandoned)
            {
                return;
            }
            _union_transparent(layout, walk, count);
            _write_results(layout, walk, count);
        }

        static void _close_all_open_to(_layout_t *layout, uint32_t index);

        // Virtual containers whose root has been solved declare their content now, each into a nested root solved at
        // once; a callback may declare more (a virtual inside a cell, a popup from a row), so the list is revisited
        // until every solvable one has run. **A refusal stops it**: the content latched by its
        // own declaration, or any room of its nested root's solve - the frame is abandoned, the elements the callback
        // left open are closed as for any frame (the shadow chain past the latch), and nothing after it is solved. The
        // latch is asked at each step's boundary, so each single ask is backed by the next one; the stop after the
        // content's close is kept even so, since `_walk_subtree` after a latch would clear and write the solve's walk,
        // and a phase never half-writes.
        static void _run_virtuals(_layout_t *layout)
        {
            _builder_t *builder = layout->builder;
            for (uint32_t virtual_index = 0; virtual_index < builder->virtuals.length; virtual_index++)
            {
                const _virtual_t record = builder->virtuals.data[virtual_index]; // by value: the callback may grow the list
                uint32_t index = record.element;
                _solve_t *solve = _solve(layout, index);
                if (record.declared || !solve->solved_root || solve->hidden || solve->deferred)
                {
                    continue; // already declared, not solved yet (a later root, an anchored box not placed yet), or collapsed away
                }
                builder->virtuals.data[virtual_index].declared = true;
                const box_t *box = _box(layout, index);
                float32_t scale = _scale(layout, index); // the container's: its viewport and content are in its points
                viewport_t viewport = {};
                viewport.offset_x = solve->offset_points[0]; // the store's number, never `offset / scale` - see _solve_t::offset_points
                viewport.offset_y = solve->offset_points[1];
                viewport.size = {_non_negative(solve->size[0] - _padding(box, 0, scale)) / scale, _non_negative(solve->size[1] - _padding(box, 1, scale)) / scale};
                viewport.scale = scale;
                float32_t root_x = solve->position[0];
                float32_t root_y = solve->position[1];
                float32_t width = solve->size[0];
                float32_t height = solve->size[1];
                rectangle_t clip = solve->clip;
                uint32_t root_of = solve->solved_root;

                // Into the room `_declare_root` asked for the open list: only the root is open
                // here, and what the callback opens it grows by asking and is closed below, so one record at a time
                // over the root.
                list_push_reserved(&builder->open) = {index, record.seed, record.scope, _open_kind_t::box};
                if (record.content.declare)
                {
                    record.content.declare(record.content.user_data, builder->self, viewport);
                }
                while (builder->open.length > 1 && list_last(&builder->open)->element != index)
                {
                    _close_all_open_to(layout, index); // anything the callback left open: closed with a diagnostic
                }
                _close_element(builder);
                if (builder->abandoned)
                {
                    return; // the content latched: its writes land under their ids, and nothing after it is solved
                }

                // the nested root: the container's own rectangle, its children absolute against the viewport
                _walk_subtree(layout, index);
                uint32_t count = layout->walk.length;
                uint32_t *walk = builder->abandoned ? nullptr : allocate_array<uint32_t>(&builder->allocator, count);
                if (!walk)
                {
                    _abandon(builder, "a virtual container's walk");
                    return;
                }
                memcpy(walk, layout->walk.data, (size_t)count * sizeof(uint32_t));
                _size_tree(layout, index, walk, count, true, width, true, height);
                if (builder->abandoned)
                {
                    return;
                }
                _solve_t *root = _solve(layout, index);
                root->solved_root = root_of;
                root->virtual_leaf = true;
                root->offset[0] = viewport.offset_x * (float64_t)scale;
                root->offset[1] = viewport.offset_y * (float64_t)scale;
                _finish_tree(layout, index, walk, count, root_x, root_y, clip, true);
                if (builder->abandoned)
                {
                    return;
                }
                for (uint32_t walk_index = 0; walk_index < count; walk_index++)
                {
                    _solve(layout, walk[walk_index])->solved_root = root_of; // the anchor lookups and later virtuals see them as solved
                }
            }
        }

        // **An element placed against this frame's rectangles** (box_t::anchor):
        // each anchored box of the root, in declaration order, once the root's own pass and its
        // virtual containers' content are placed. Its function answers its offset in its parent's
        // points, called in the scope its children have with `placing` set - every declaring door
        // refuses, and `element_result` answers what of this root is placed (input.cpp) - and the
        // box is placed from there with its whole subtree, by the pass that places a root, so an
        // anchored box inside it is left for its own call and a virtual container in it declares
        // its content after. One called later reads it placed. A virtual's content may declare
        // more, so the list is walked by index as it grows.
        static void _run_anchors(_layout_t *layout, uint32_t root)
        {
            _builder_t *builder = layout->builder;
            for (uint32_t anchor_index = 0; anchor_index < builder->anchors.length; anchor_index++)
            {
                const _placed_t record = builder->anchors.data[anchor_index]; // by value: the content declared below may grow the list
                uint32_t index = record.element;
                if (index >= layout->solves.length || _element(layout, index)->root != root || !_solve(layout, index)->deferred)
                {
                    continue; // another root's, placed already, or in nothing its root's pass reached (collapsed away)
                }
                const box_anchor_t anchor = _box(layout, index)->anchor;
                // Into the room `_declare_root` asked for the open list: only the root is open
                // here, and the function opens nothing (`placing` refuses every declaring door), so one record at a
                // time over the root.
                list_push_reserved(&builder->open) = {index, record.seed, record.scope, _open_kind_t::box};
                builder->placing = index;
                builder->placing_anchor = true;
                vector2_t answer = anchor.function(anchor.user_data, builder->self, {index});
                builder->placing = 0;
                builder->placing_anchor = false;
                list_pop(&builder->open);
                const box_t *box = _box(layout, index);
                if (!isfinite(answer.x) || !isfinite(answer.y))
                {
                    _diagnose(builder, diagnostic_kind_t::invalid_anchor, index, "\"%s\": its anchor answered an offset that is no number (%g, %g); it stands at its declared offset", _element(layout, index)->name,
                              (float64_t)answer.x, (float64_t)answer.y);
                    answer = box->offset;
                }
                _solve_t *solve = _solve(layout, index);
                float32_t scale = _scale(layout, index); // an offset is the box's own number, as `box_t::offset` is
                float32_t x = solve->base[0] + answer.x * scale;
                float32_t y = solve->base[1] + answer.y * scale;
                rectangle_t clip = solve->clip; // its parent's, worked out where its root's pass left it
                _walk_subtree(layout, index);
                uint32_t count = layout->walk.length;
                uint32_t *walk = builder->abandoned ? nullptr : allocate_array<uint32_t>(&builder->allocator, count);
                if (!walk)
                {
                    _abandon(builder, "an anchored box's walk");
                    return;
                }
                memcpy(walk, layout->walk.data, (size_t)count * sizeof(uint32_t));
                for (uint32_t walk_index = 0; walk_index < count; walk_index++)
                {
                    _solve(layout, walk[walk_index])->deferred = false; // an anchored box inside it is left again by the pass, for its own call
                }
                _finish_tree(layout, index, walk, count, x, y, clip, false);
                if (!builder->abandoned)
                {
                    _run_virtuals(layout); // a virtual container inside it declares its content now its place is known
                }
                if (builder->abandoned)
                {
                    return;
                }
            }
        }

        static void _close_all_open_to(_layout_t *layout, uint32_t index)
        {
            _builder_t *builder = layout->builder;
            _open_t top = *list_last(&builder->open);
            if (top.element == index)
            {
                return;
            }
            const _element_t *element = _element(layout, top.element);
            _diagnose(builder, diagnostic_kind_t::unbalanced, top.element, "\"%s\" was still open when a virtual container's declare returned; closed", element->name);
            _close_element(builder);
        }

        // The placement rule for a floating root, in pixels: on the chosen side of the anchor,
        // flipped when it fits opposite but not there, capped to the roomier side when it fits
        // on neither (the content then scrolls), aligned along the anchor's edge - a menu's
        // start flips to end when there is no room, a tooltip's center only clamps - and finally
        // clamped into the window: an anchor scrolled off the display must not take its layer
        // with it.
        // `resolved_side` is which side it actually came out on: the flip above is decided here
        // and nothing outside could work it out, which is what an arrow has to be drawn from.
        //
        // **A negative gap is overlap**, and all three steps read it so: the root needs that much
        // less room on a side, the flip is the exact mirror - over the opposite edge by the same
        // amount - and the clamp comes after both. What a thing drawn *over* its anchor's corner
        // says: `{above, end, -overlap}` is lifted off the anchor with its foot inside the top edge.
        //
        // `inside_when_crowded` is the one root that is never capped, the core's drag image on the
        // focus: beside its anchor where a side has room, and where neither
        // has, **inside the anchor's own edge on the side asked for** - a capped root is for
        // content that scrolls, and a carried thing's picture squeezed into the 20 points beside a
        // list that fills its pane is a sliver. The root's padding is then its inset from that edge.
        static void _place_floating(rectangle_t anchor, const float32_t size[2], const placement_t &placement, float32_t gap, rectangle_t outer, float32_t position[2], bool *capped, uint32_t *capped_axis, float32_t *cap, side_t *resolved_side = nullptr,
                                    bool inside_when_crowded = false)
        {
            uint32_t side_axis = (placement.side == side_t::below || placement.side == side_t::above) ? 1 : 0;
            uint32_t along = 1 - side_axis;
            float32_t anchor_min[2] = {anchor.x, anchor.y};
            float32_t anchor_max[2] = {anchor.x + anchor.width, anchor.y + anchor.height};
            float32_t outer_min[2] = {outer.x, outer.y};
            float32_t outer_max[2] = {outer.x + outer.width, outer.y + outer.height};

            bool primary_after = placement.side == side_t::below || placement.side == side_t::right;
            float32_t room_after = outer_max[side_axis] - anchor_max[side_axis] - gap;
            float32_t room_before = anchor_min[side_axis] - outer_min[side_axis] - gap;
            float32_t room_primary = primary_after ? room_after : room_before;
            float32_t room_other = primary_after ? room_before : room_after;
            bool after = primary_after;
            *capped = false;
            *capped_axis = side_axis;
            *cap = 0.0f;
            float32_t extent = size[side_axis];
            bool inside = false;
            if (extent <= room_primary + EPSILON)
            {
                after = primary_after;
            }
            else if (extent <= room_other + EPSILON)
            {
                after = !primary_after;
            }
            else if (inside_when_crowded)
            {
                after = primary_after;
                inside = true;
            }
            else
            {
                after = room_after >= room_before;
                float32_t room = _non_negative(after ? room_after : room_before);
                if (room < extent)
                {
                    *capped = true;
                    *cap = room;
                    extent = room;
                }
            }
            position[side_axis] = after ? anchor_max[side_axis] + gap : anchor_min[side_axis] - gap - extent;
            if (inside)
            {
                position[side_axis] = after ? anchor_max[side_axis] - extent : anchor_min[side_axis]; // its edge on the anchor's, on the side asked for
            }
            if (resolved_side)
            {
                *resolved_side = side_axis == 1 ? (after ? side_t::below : side_t::above) : (after ? side_t::right : side_t::left);
            }

            float32_t length = size[along];
            switch (placement.align)
            {
            case alignment_t::center:
                position[along] = (anchor_min[along] + anchor_max[along]) * 0.5f - length * 0.5f;
                break;
            case alignment_t::end:
                position[along] = anchor_max[along] - length;
                if (position[along] < outer_min[along] && anchor_min[along] + length <= outer_max[along])
                {
                    position[along] = anchor_min[along]; // no room growing back: forward from the anchor's start instead
                }
                break;
            case alignment_t::start:
            default:
                position[along] = anchor_min[along];
                if (position[along] + length > outer_max[along] && anchor_max[along] - length >= outer_min[along])
                {
                    position[along] = anchor_max[along] - length; // no room growing forward: back from the anchor's end instead
                }
                break;
            }

            float32_t extents[2] = {size[0], size[1]};
            extents[side_axis] = extent;
            for (uint32_t axis = 0; axis < 2; axis++)
            {
                if (extents[axis] >= outer_max[axis] - outer_min[axis] || position[axis] < outer_min[axis])
                {
                    position[axis] = outer_min[axis];
                }
                else if (position[axis] + extents[axis] > outer_max[axis])
                {
                    position[axis] = outer_max[axis] - extents[axis];
                }
            }
        }

        static const _floating_t *_floating_of(const _builder_t *builder, uint32_t root)
        {
            const _floating_t *record = nullptr;
            for (uint32_t floating_index = 0; floating_index < builder->floatings.length; floating_index++)
            {
                if (builder->floatings.data[floating_index].element == root)
                {
                    record = &builder->floatings.data[floating_index];
                }
            }
            return record;
        }

        // Has a solve covered this element yet. An element declared since the last root was
        // prepared - by a virtual container's callback - has no entry at all.
        static bool _root_solved(_layout_t *layout, uint32_t element) { return element < layout->solves.length && _solve(layout, element)->solved_root != 0; }

        static void _solve_floating(_layout_t *layout, uint32_t root)
        {
            _builder_t *builder = layout->builder;
            _walk_subtree(layout, root);
            uint32_t count = layout->walk.length;
            uint32_t *walk = builder->abandoned ? nullptr : allocate_array<uint32_t>(&builder->allocator, count);
            if (!walk)
            {
                _abandon(builder, "a floating root's walk"); // nothing of it is solved
                return;
            }
            memcpy(walk, layout->walk.data, (size_t)count * sizeof(uint32_t));
            const _floating_t *record = _floating_of(builder, root);
            // **Never narrower than its anchor** along the edge it hangs from, in pixels - the
            // anchor's on the screen whatever zoom it stands in - as a floor in
            // the one solve, which a fit minimum is. A flip keeps the axis, so the side asked for
            // says which it is.
            float32_t anchor_floor[2] = {};
            if (record && record->no_narrower_than_anchor && record->anchor_id)
            {
                uint32_t anchor_index = _id_set_find(&builder->ids, record->anchor_id);
                if (anchor_index && _root_solved(layout, anchor_index))
                {
                    rectangle_t against = _element(layout, anchor_index)->rectangle;
                    bool vertical = record->placement.side == side_t::below || record->placement.side == side_t::above;
                    anchor_floor[vertical ? 0 : 1] = vertical ? against.width : against.height;
                }
            }
            _size_tree(layout, root, walk, count, false, 0.0f, false, 0.0f, anchor_floor);
            if (builder->abandoned)
            {
                return;
            }

            rectangle_t anchor = {};
            placement_t placement = {};
            if (record)
            {
                placement = record->placement;
                uint32_t anchor_index = record->anchor_id ? _id_set_find(&builder->ids, record->anchor_id) : 0;
                bool anchored = anchor_index && _root_solved(layout, anchor_index);
                if (record->anchor_id && (!anchored || _solve(layout, anchor_index)->hidden))
                {
                    // **A root anchored to an element stands beside it or nowhere** (the overlay's
                    // rule, every root's): the element is not in this frame
                    // - a slot scrolled out of a virtual list while its thing is carried on it, the
                    // row a context menu was opened on - or is collapsed away, and a root placed
                    // against what it did not name would stand in the window's corner, or at the
                    // element's own point read as the window's. Hidden, with everything in it: not
                    // drawn, not hit, no virtual content asked for - and back on its anchor in the
                    // frame the element is.
                    for (uint32_t walk_index = 0; walk_index < count; walk_index++)
                    {
                        _solve(layout, walk[walk_index])->hidden = true;
                    }
                    _write_results(layout, walk, count);
                    return;
                }
                if (anchored)
                {
                    anchor = _element(layout, anchor_index)->rectangle;
                    if (record->at_point)
                    {
                        // a point in the element's own points from its top-left, placed from this
                        // frame's rectangle and scale: it rides whatever moved the element
                        float32_t element_scale = _scale(layout, anchor_index);
                        anchor = {anchor.x + record->anchor_point.x * element_scale, anchor.y + record->anchor_point.y * element_scale, 0.0f, 0.0f};
                    }
                }
                else
                {
                    // window points: the doors turn the caller's points into the window's where it
                    // is handed, so the context's scale is the one that applies
                    anchor = {record->anchor_point.x * layout->state->scale, record->anchor_point.y * layout->state->scale, 0.0f, 0.0f};
                }
            }
            _solve_t *solve = _solve(layout, root);
            float32_t scale = _scale(layout, root); // the root's: the window's, by the scope fold, unless it says a zoom of its own
            float32_t position[2];
            bool capped = false;
            uint32_t capped_axis = 0;
            float32_t cap = 0.0f;
            bool centred = record && !record->anchor_id && !record->at_point && record->anchor_point.x == 0.0f && record->anchor_point.y == 0.0f; // nothing to be placed against: a modal sits in the middle
            // **Held to its window along its anchor's edge too**: a root wider than the window across the
            // side it stands on - a menu whose row holds a long second text - is solved again at the window's extent,
            // its fit children held to it and its truncating leaves giving way, the way the side axis is held when
            // neither side has room. A root that fits solves as it did. Never the one root that is never capped
            // (`inside_when_crowded`, the drag image on the focus).
            uint32_t along = centred || placement.side == side_t::below || placement.side == side_t::above ? 0 : 1;
            float32_t window_along = along == 0 ? layout->outer.width : layout->outer.height;
            bool holds[2] = {false, false};
            float32_t held[2] = {0.0f, 0.0f};
            if (!(record && record->inside_when_crowded) && solve->size[along] > window_along + EPSILON)
            {
                holds[along] = true;
                held[along] = window_along;
                _size_tree(layout, root, walk, count, holds[0], held[0], holds[1], held[1], anchor_floor);
                if (builder->abandoned)
                {
                    return;
                }
                solve = _solve(layout, root);
            }
            if (centred)
            {
                anchor = {layout->outer.x + layout->outer.width * 0.5f, layout->outer.y + layout->outer.height * 0.5f, 0.0f, 0.0f};
                placement.side = side_t::below;
                placement.align = alignment_t::center;
                placement.gap = -solve->size[1] * 0.5f / scale; // half its own height back up from the point
            }
            // An arrow is drawn in the gap, so the gap has to hold it: the sheet is pushed that
            // much further from the anchor and the pointer spans what is left between them.
            float32_t arrow = record && !centred ? record->arrow * scale : 0.0f;
            side_t resolved = placement.side;
            _place_floating(anchor, solve->size, placement, placement.gap * scale + arrow, layout->outer, position, &capped, &capped_axis, &cap, &resolved, record && record->inside_when_crowded);
            if (capped)
            {
                // the roomier side's extent is imposed and the tree solved again against it - with
                // the anchor's floor kept on the other axis, and the window's along it where it was
                // held there: both axes may be held in one frame
                holds[capped_axis] = true;
                held[capped_axis] = cap;
                _size_tree(layout, root, walk, count, holds[0], held[0], holds[1], held[1], anchor_floor);
                if (builder->abandoned)
                {
                    return;
                }
                solve = _solve(layout, root);
            }
            float32_t root_x = _snap(position[0]);
            float32_t root_y = _snap(position[1]);
            rectangle_t box = {root_x, root_y, solve->size[0], solve->size[1]};
            if (arrow > 0.0f)
            {
                // The anchor's middle along the edge, which is where the arrow points - not the
                // sheet's middle, since the clamp below slides a sheet that would leave the
                // window and the two then differ. The emission clamps it into the sheet's own
                // span, where the corner radii are known.
                bool vertical = resolved == side_t::below || resolved == side_t::above;
                float32_t center = vertical ? anchor.x + anchor.width * 0.5f : anchor.y + anchor.height * 0.5f;
                if (!list_push(&builder->arrows, {root, resolved, center, arrow}))
                {
                    _abandon(builder, "a floating root's arrow"); // nothing of it is placed
                    return;
                }
                // and the root's own clip has to let it out: an element is clipped to its
                // rectangle, and the arrow is the one thing of a root's that is outside it
                box.x -= resolved == side_t::right ? arrow : 0.0f;
                box.y -= resolved == side_t::below ? arrow : 0.0f;
                box.width += vertical ? 0.0f : arrow;
                box.height += vertical ? arrow : 0.0f;
            }
            rectangle_t clip = _intersect(layout->outer, box);
            _finish_tree(layout, root, walk, count, root_x, root_y, clip, false);
        }

        void _solve_frame(_builder_t *builder)
        {
            _context_t *state = builder->state;
            _layout_t layout = {};
            layout.builder = builder;
            layout.state = state;
            list_init(&layout.solves, &builder->allocator, builder->elements.length);
            list_init(&layout.lines, &builder->allocator, 16);
            list_init(&layout.walk, &builder->allocator, 64);
            layout.outer = {0.0f, 0.0f, state->size.x * state->scale, state->size.y * state->scale};

            // the frame's root fills the viewport
            uint32_t root = builder->roots.data[0];
            const uint32_t *walk = builder->preorder + builder->root_walks.data[0];
            uint32_t count = builder->root_walks.data[1] - builder->root_walks.data[0];
            // **Each step stops at a refusal**: a room of the solve's own, or the latch of a
            // virtual container's content, abandons the frame, and nothing after it is solved - `end` asks at its
            // return.
            _size_tree(&layout, root, walk, count, true, layout.outer.width, true, layout.outer.height);
            if (builder->abandoned)
            {
                return;
            }
            _finish_tree(&layout, root, walk, count, 0.0f, 0.0f, layout.outer, false);
            if (builder->abandoned)
            {
                return;
            }
            _run_virtuals(&layout);
            if (builder->abandoned)
            {
                return;
            }
            _run_anchors(&layout, root); // the root and its virtual content placed: what is placed against them
            if (builder->abandoned)
            {
                return;
            }

            // Then each floating root against its anchor, in declaration order - the layers first
            // and the declared overlays (begin_overlay) after all of them. An overlay stands beside
            // an element and is declared wherever the app draws its hand, so the element may be
            // declared after it, in a layer as well as in the frame's own tree; a layer is anchored
            // to what opened it, which is declared before it. A virtual callback may add more roots
            // of either kind, so the two passes are made until one solves nothing.
            bool solved_one = true;
            while (solved_one)
            {
                solved_one = false;
                for (uint32_t pass = 0; pass < 2; pass++)
                {
                    for (uint32_t root_index = 1; root_index < builder->roots.length; root_index++)
                    {
                        uint32_t floating_root = builder->roots.data[root_index];
                        const _floating_t *record = _floating_of(builder, floating_root);
                        if ((record && record->overlay) != (pass == 1) || _root_solved(&layout, floating_root))
                        {
                            continue;
                        }
                        _solve_floating(&layout, floating_root);
                        if (!builder->abandoned)
                        {
                            _run_virtuals(&layout);
                        }
                        if (!builder->abandoned)
                        {
                            _run_anchors(&layout, floating_root);
                        }
                        if (builder->abandoned)
                        {
                            return;
                        }
                        solved_one = true;
                    }
                }
            }
        }
    } // namespace ui
} // namespace pyco
