# svg

`libpyco-svg.a` / `pyco_svg.h` - the SVG front end. It parses a strict subset of SVG
into a `shapes::figure_t`: paths with per-path paint, in the source's own viewBox units,
ready to rasterise at any size.

Three pieces, split the way the shader pipeline is:

| where | what |
|---|---|
| core `libpyco-base.a` | `shapes`: paths, the stroker, the rasteriser, the baked format |
| `libpyco-svg.a` | this: XML and path data in, `shapes::figure_t` out |
| `pyco-svgc` | the offline compiler, a CLI over this library |

A **baked icon header needs none of it** - it is already path data, so it needs the
rasteriser in core and no extra link. Link `pyco-svg` when an app loads `.svg` at run
time, the same way it links `pyco-shaders` to compile `.psl` at run time.

```cpp
svg::result_t result = svg::load("home.svg", allocator);
if (!result.ok)
{
    log_error("%s", result.messages);
}
shapes::rasterize(&mask, result.figure, shapes::fit(result.figure, 32, 32));
svg::free(&result);
```

`svg::parse(description)` takes text instead of a path. A figure is produced **whole or not
at all**: on failure the figure is empty and every problem found is in `messages`, because
a half-parsed drawing that renders anyway is worse than none - it looks like it worked.

## The subset, and why it is a hard error

Anything outside the subset is refused with a line and column rather than ignored. This is
the shader language's philosophy applied to a format that is far more permissive: an SVG
feature that is quietly dropped is one that quietly changes what you see, and the failure
mode is "why is this the wrong shape" months later.

- **elements** `svg`, `g`, `path`, `rect`, `circle`, `ellipse`, `line`, `polyline`,
  `polygon`. `title`, `desc` and `metadata` are skipped, because they draw nothing.
  Everything else - `defs`, `use`, `text`, `image`, `clipPath`, `mask`, `filter`,
  gradients - is an error.
- **attributes** the geometry ones per element, plus `viewBox`, `preserveAspectRatio`
  (only `xMidYMid meet`, which is what `shapes::fit` does), `transform`, `style`, and the
  presentation properties `fill`, `stroke`, `fill-rule`, `stroke-width`,
  `stroke-linecap`, `stroke-linejoin`, `stroke-miterlimit`, `opacity`, `fill-opacity`,
  `stroke-opacity`, `display`. `id`, `class`, `role`, `aria-*`, `data-*`, `xmlns*` and
  anything carrying a namespace prefix (`xml:`, `xlink:`, `inkscape:`, `sodipodi:`) are
  ignored - none of them can move a pixel.
- **colors** `none`, `currentColor`, `#rgb`, `#rgba`, `#rrggbb`, `#rrggbbaa`,
  `rgb()` / `rgba()` with numbers or percentages, and the 148 CSS named colors. A
  misspelt name is an error, not a silent black.
- **transforms** `matrix`, `translate`, `scale`, `rotate` (with or without a centre),
  `skewX`, `skewY`.
- **lengths** unitless or `px`, `pt`, `pc`, `in`, `cm`, `mm` against the reference 96 dpi
  pixel. `%`, `em` and `ex` are refused: they measure against a viewport or a font that a
  resolution-independent figure does not have.
- **XML** comments, the declaration, DOCTYPE (internal subsets included), CDATA, both
  quote styles, the five predefined entities and numeric character references.

## What the parse resolves

- The **root's presentation attributes are inherited like any other element's**. This is
  not a footnote: a whole outline icon set is `fill="none" stroke="currentColor"
  stroke-width="2"` on `<svg>` with nothing on the paths at all, so a parser that skips
  them renders every outline icon as a solid blob.
- An element's **`transform` is folded into its points**, because a figure carries one
  transform for the whole drawing rather than one per path. A stroke width is scaled to
  match. A shearing or unequally scaled transform would need a stroke whose width varies
  with direction, which a figure cannot carry, so that combination is refused rather than
  drawn at some average.
- The **viewBox's origin is folded away** too: paths come out in viewBox units starting at
  zero, and `figure.size` is the box's width and height.
- **Fill and stroke on one element become two paths**, fill first, which is SVG's paint
  order and the reason paint is per path.
- A fill of geometry that **encloses no area** is not stored. SVG's initial fill is black,
  so without that every `<line>` would bake a path that can never draw.
- A paint whose effective alpha reaches zero is dropped, and `display:none` removes the
  element.
- `currentColor` is a flag on the paint (`paint.current_color`), not a sentinel color, so
  a half-transparent `currentColor` still means something.
- After a closepath, a drawing command starts a new subpath at the closed one's start -
  written out as a real moveto, so every subpath in the result begins with one.

## Diagnostics

`messages` is one `name:line:column: error: text` per line, and the column points inside
the attribute value, not just at the attribute: a `d` with one bad number in eighty is
otherwise a needle in a haystack.

```
home.svg:3:31: error: d: arc takes rx ry rotation large-arc-flag sweep-flag x y, and the two flags must be 0 or 1
```

Parsing collects errors rather than stopping at the first, up to a limit.

## pyco-svgc

```
pyco-svgc [--check] [--png <directory>] [--sheet <file.png>] [--size N] [--columns N] <file-or-directory>...
```

Directories are walked for `.svg`. `--check` parses and reports; `--png` rasterises each
input to its own file; `--sheet` tiles every input into one image, which is how a whole
icon set is reviewed at a glance after a change to the parser or the rasteriser.

## Tests

`pyco-svg-tests` parses small documents and checks what came out - geometry by
comparing a compact form against its longhand, and every diagnostic by the text of its
message - then, given a directory, sweeps a real icon set:

```
build/debug/bin/pyco-svg-tests                      the built-in cases
build/debug/bin/pyco-svg-tests <directory of .svg>  and a sweep over a real set
```

The sweep rasterises as well as parses, and the whole run is leak-checked through a
tracking allocator. Thousands of files written by other people are the half that finds
what hand-written cases do not.
