# shapes

2D vector geometry: build a path, transform it, fill or stroke it into an 8-bit coverage
mask. There is no color, no blending and no backend here - a mask is a CPU buffer the
caller does what it likes with. It is the layer under the icon runtime, and it is what
`pyco-svg` parses SVG into.

The module is called `shapes` and not `vector` because `vector` is the parameter name of
most of pyco base's math functions; a namespace of that name would be shadowed inside every
one of them.

## Paths

`path_t` is two parallel lists - one byte of `command_t` per segment and the points those
commands consume. `= {}` is an empty path that grows on the default allocator;
`path_init(&path, allocator)` picks another.

```cpp
shapes::path_t path = {};
shapes::path_init(&path, allocator);
shapes::move_to(&path, {5, 12});
shapes::line_to(&path, {5, 19});
shapes::arc_to(&path, {2, 2}, 0.0f, false, false, {7, 21});
shapes::close(&path);
```

Points are in whatever units the caller works in. Nothing is baked into them: the
transform passed at rasterise time maps them to mask pixels, so one path serves every size
it is ever drawn at. That is the whole reason icons stay crisp at any DPI.

`arc_to` takes SVG's endpoint form (radii, rotation, the two flags, the end point) and
folds it into cubics as it is added, so flattening, stroking and the baked format never
carry the centre-parameterisation maths. `add_rectangle`, `add_rounded_rectangle`,
`add_ellipse` and `add_circle` each append one closed subpath, and they all wind the same
way - a negative radius moves where the ellipse *starts*, not which way it goes round. Two
of them nested are a disc under `nonzero` and a ring under `even_odd`; a hole under
`nonzero` needs a subpath wound the other way, which is what an SVG source supplies.

`bounds(path)` is tight: the extrema of each curve are solved for rather than approximated
by the control hull, so a figure's box is its ink and not its handles.

## Transforms

`transform_t` is a 2x3 affine, the same `matrix(a b c d e f)` SVG writes:
`x' = a*x + c*y + e`, `y' = b*x + d*y + f`. `transform_multiply(first, second)` applies
`first` and then `second`. `transform_magnitude` is the uniform scale it applies, which is
what converts a tolerance in output pixels into one in the path's own units.

## Stroking

A stroked path is not turned into a single offset outline. It becomes a pile of
overlapping pieces - a quad per segment, a wedge or a disc per join, a cap per end - all
wound the same way and filled with `nonzero`, which unions them.

The alternative, offsetting the path as one outline, means solving that outline's
self-intersections. A stroked icon crosses itself constantly (any corner tighter than the
stroke width does it), so that is the hard case rather than the rare one. The pile costs
more edges and no correctness.

`stroke_to_path(&outline, path, stroke, tolerance)` exposes the expansion; `stroke(...)`
below does it and rasterises in one call. Round joins and round caps are both stamped as a
full disc at the vertex - the rest of the disc is already covered by the segments either
side, so one primitive serves joins, caps and the dot a zero-length subpath renders as.

Zero-length subpaths follow SVG: a dot under a round or square cap, nothing under a butt
cap.

## Rasterising

`mask_t` is 8-bit coverage, row-major, 0 outside and 255 fully covered.

```cpp
shapes::mask_t mask = {};
shapes::mask_init(&mask, allocator, 32, 32);
shapes::fill(&mask, path, shapes::transform_identity(), shapes::fill_rule_t::nonzero);
```

`fill` and `stroke` compose into the mask with `max()` rather than replacing it, so the
several paths of one icon - including ones that are filled and stroked over each other -
union cleanly instead of darkening at the seams. Anything outside the mask is clipped.
`scratch` holds the working lists for the call; null means `allocator_temporary()`, and
any other allocator works too - everything allocated is freed before the call returns, and
the scratch reaches every stage including the stroker, so a call with an explicit
allocator works on a thread that has no temporary arena.

Horizontal coverage is exact: the scanline crossings are solved for, not sampled, so half
a pixel of a column is exactly half a pixel of coverage. Vertically each pixel row is cut
into 16 sub-scanlines. Both fill rules run through the same path, which is why `even_odd`
is available at all - the signed-area accumulators that some rasterisers use are faster
but can only express `nonzero`.

Curves are flattened to within **a twentieth of a pixel**. That is tighter than the usual
quarter-pixel because chord flattening only ever cuts the corner: the error is one-sided
and accumulates around a closed curve, so a loose tolerance *thins* every round shape
rather than blurring it. At a quarter-pixel a filled circle came out nearly 1 % short of
its own area. Discs are stamped with their vertices pushed out to straddle the true
circle rather than sitting inside it, for the same reason - inscribed, the dot ending a
2 pixel stroke was a tenth too small.

## Figures

A figure is what one SVG file becomes: paths, each with its own paint. Paint is per path
and not per figure because real icon sets mix the two - 49 of Tabler's 6184 icons are part
filled and part stroked.

```cpp
shapes::figure_t figure = {};
shapes::figure_init(&figure, allocator);
figure.size = {24, 24}; // the source's own box, the units the paths are in

shapes::paint_t paint = {};
paint.kind = shapes::paint_kind_t::stroke;
paint.stroke.width = 2.0f;
paint.stroke.cap = shapes::cap_t::round;
shapes::path_t *outline = shapes::figure_add(&figure, paint);
// ... build into `outline` ...

shapes::rasterize(&mask, figure, shapes::fit(figure, 32, 32));
```

The pointer `figure_add` returns lives in `figure->paths`, so the next `figure_add` may
move it - the same contract `list_push` has with `list_last`. Build one path before adding
the next, or index `figure->paths` rather than holding the pointer.

`figure_add` reuses a paint already in the figure rather than adding a second identical
one; paints are referenced by a one-byte index (`MAXIMUM_FIGURE_PAINTS` = 255), which is
what keeps a baked set of thousands of icons from being mostly paint. `paint.current_color`
is SVG's `currentColor`: the color comes from wherever the figure is drawn, and
`color.a` still scales it, so a half-transparent `currentColor` is expressible - which it
would not be if "transparent" were itself the marker.

`fit(figure, width, height)` is the transform that centres the figure's box in a mask of
that size, keeping the aspect ratio.

## The baked format

`encode` / `decode` are the compact form `pyco-svgc` writes into a header and the icon
runtime reads back. Coordinates go to 16-bit fixed point over a scale computed from the
figure itself, so precision follows the source's units instead of assuming a 24-unit icon
box: a 24-unit figure resolves to under a thousandth of a unit. Commands are one byte,
counts are varints, everything is little-endian and written a byte at a time, so a header
baked on one machine decodes on any other. `FIGURE_FORMAT_VERSION` is checked on decode,
and a corrupt or truncated blob is refused with a message rather than decoded into noise.
The head is the version and then the figure's box, so `figure_size(set, index, &size)` reads a
figure's viewBox from those bytes alone, never past the figure's own: a
symbol drawn at its own size is sized every frame without a decode.

## Surfaces

A mask is coverage and nothing else. `surface_t` is the small compositing surface next to
it - RGBA8 with straight alpha, row-major, `= {}` empty - that turns coverage into pixels,
and it is exactly what the ui's software renderer is made of:

```cpp
shapes::surface_t surface = {};
shapes::surface_init(&surface, allocator, width, height);       // transparent black
shapes::surface_clear(&surface, {0.1f, 0.1f, 0.1f, 1.0f});
shapes::composite(&surface, mask, color, {x, y});                // coverage times color, source over
shapes::composite_gradient(&surface, mask, from, to, start, end, {x, y});
shapes::composite_gradient(&surface, mask, run, gradient_kind_t::radial, centre, rim, {x, y}); // a gradient_t
shapes::blit(&surface, picture, {0, 0, 32, 32}, {x, y, 64, 64}, {.tile = true, .repeat = {2, 2}});
shapes::surface_free(&surface);
```

`composite` places the mask's (0, 0) at `origin` (whole pixels) and blends each covered
pixel source-over with the color's alpha times the coverage; the gradient forms take the
color at each pixel's centre from a run of stops (`gradient_t`, core) laid linear, radial or
angular by `start` and `end` in surface pixels - `gradient_position` then `gradient_evaluate`,
so the run's spread says what happens past its ends - and the two-color form is that with
`gradient_two(from, to)` laid linear, which clamps beyond `start` and `end` as it always has.
`blit` draws a region of another surface (source pixels; an atlas is the normal case) onto
a destination rectangle: every destination pixel is mapped back into the source, so the
region scales and, through `blit_options_t::transform`, rotates; `tile` repeats the region
`repeat` times across the destination instead of stretching it once; `nearest` picks the
pixel under the point instead of the bilinear four (pixel art at an integer scale);
`coverage` is a mask at `coverage_origin` that scales every pixel's alpha - a rounded
corner, a clip - and without one the destination rectangle's own pixel coverage applies.
A source is straight alpha unless `premultiplied` says its color already carries its alpha, as
a text atlas's color page does: the taps are then averaged as they are,
which is what keeps an emoji's edge from a dark fringe. Bilinear taps stay half a pixel in from the region's edges and never leave it, so a region
cut from an atlas does not bleed its neighbours. Values are composited as they are, in
whatever space they were written: there is no color management here, and the ui's two
renderers agree because the gpu one blends the same way on an `sdr` target.

### A figure in its own paints

`rasterize` unions every path of a figure into one coverage: right for an icon drawn in the
color of wherever it stands, and wrong for a picture of several colors - a tile and the mark on
it would come out one shape. `draw` keeps them apart:

```cpp
shapes::draw(&surface, figure, shapes::fit(figure, surface.width, surface.height));             // currentColor as white
shapes::draw(&surface, figure, transform, {0.9f, 0.2f, 0.1f, 1.0f});                             // currentColor as this
```

Each path is filled, its fill rule kept, or stroked into a mask the surface's size, and
composited source over in its paint's color, one after another in the figure's order: a later
path is drawn over an earlier one. A `currentColor` path takes `current_color`, its alpha times
the paint's, and every paint's alpha carries the source's opacity, as `pyco_svg` writes it. The
mask and the edges come from `scratch` (null: `allocator_temporary()`). It is false, with
`set_error`, for a surface with no storage or a path naming a paint the figure does not have,
the paths before that one drawn.

A surface's pixels are laid out as an `image_t`'s - RGBA8, straight alpha, row-major, tightly
packed - so what reads an image reads a surface through one line, its pixels shared and not
copied, and freed by one of the two, never both:

```cpp
image_t image = {surface.width, surface.height, surface.pixels, surface.allocator};
application::set_icon(image); // or image_save_png, image_thumbnail, a texture's upload
```
