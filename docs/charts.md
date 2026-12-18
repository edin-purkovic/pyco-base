# Charts

> `namespace pyco::ui`, built on the public
> core exactly as every other component is, and available in the `nographics` build.

A chart is three things: a coordinate transform, a set of marks drawn through it, and its inverse.
The transform and the inverse are the library's; the data is the app's; the meaning is the app's.

```cpp
ui::series_t series = {.x = ui::channel(times), .y = ui::channel(values), .count = count, .ordered = true};

ui::begin_chart(frame, &chart, {.title = "Throughput",
                                .x = {.kind = ui::scale_kind_t::time, .grid = true},
                                .y = {.grid = true},
                                .interactions = ui::CHART_INTERACTIVE,
                                .box = {.id = "throughput"}});
ui::chart_line(frame, &chart, series, {.style = {.label = "requests"}});
ui::end_chart(frame, &chart);

if (chart.picked.valid) { ui::tooltip(frame, ui::format(frame, "%.1f", chart.picked.y)); }
```

## Every call takes the chart

There is no ambient current chart, as there is no ambient current grid or table. The frame's state
lives in `chart_t::_frame` and the caller handing the same struct to each call is what makes it
reachable: the state store applies its writes at `end`, so a component whose calls hand each other
something *within* one frame cannot keep it there.

## A mark is recorded; `end_chart` draws

This is the decision the rest follows from. A fitted domain is derived from the data, the data is
known only when a mark is called, and a mark cannot be drawn before the domain exists. So a mark
call copies its series and options into the frame and returns, and one draw phase inside
`end_chart` resolves the fit, chooses the ticks, places the plot, draws the frame, then the marks
**in the order they were called**, then the legend, the brush and the crosshair.

The alternative - fitting from the previous frame's extent - is a frame of lag on every axis,
visible as an axis that snaps a beat after the data changes. That is the trap `toolbar_items` is
written to avoid.

Two consequences worth knowing:

- `chart_t::plot` and its scales are valid **inside** a `chart_custom` callback and after
  `end_chart` returns, not between the two.
- The legend's entries are real items, declared in `end_chart` because their geometry is only known
  once every mark has been called. They get the hand, the inspector sees them, and a click is the
  core's own `clicked` with its own click run.

## A chart is not a transform root

`ui::transform_t` could carry a chart's pan and zoom, and it would be wrong: a transform root scales
the line widths, the markers and the axis labels along with the data. A chart projects its own
points through the scales and draws in the element's own points, so a zoom changes *what* is shown
and nothing about how thick it is drawn. The transform root is right for a node graph, where zoom
is meant to scale everything, and that is the distinction between the two.

## The frame

What surrounds the plot is the frame's, drawn in `end_chart` with everything else:

- the **title**, and the **subtitle** under it in the axis-label paint, each on a line of its own and
  cut with an ellipsis at the chart's width rather than run off its edge - the whole title is the
  element's label;
- the **axes' names** (`axis_options_t::label`). The renderer has no rotation, so a name is written
  across rather than along: y's above its own labels on the left and y2's above its own on the right,
  right-aligned, both on a line kept between whatever is above the plot and the plot, and x's under
  its labels at the plot's end. It is Observable Plot's convention, and it reads without tilting the
  head;
- the **second axis**, once a mark asks for it with `series_style_t::secondary`: its line, ticks and
  labels on the right, its own grid if asked, and a read-out of its own;
- the **legend**, a scroll container of real items: beside the plot as wide as its widest entry and at
  most `maximum_extent`, scrolling down when it is longer than the plot is tall; above or below it,
  its entries wrapped into rows each aligned along its side, at most `maximum_extent` tall - a third
  of the chart unsaid - and scrolling past that, with the core's own wheel and bar, its names kept
  clear of the bar. Below the plot by default, `side_t`'s zero. It was drawn into the chart's own
  buffer and cut wherever its room ended, the tenth of ten series simply not there. A pie's legend
  lists its slices, by `pie_options_t::names`; a slice's entry toggles nothing, being part of one
  mark rather than a series;
- a y label **held flush** at either end of its axis: one stands centred on its tick, so a label at
  the plot's top or foot hung half a line past it - into the subtitle and the axes' names, or off the
  element where nothing was above. It is held flush with the plot's edge, as the x axis's end labels
  are held inside the chart (Vega's `labelFlush`); insetting the plot by the half line instead cost a
  small chart one of its ticks;
- and all of it **inside the box's padding**: a chart in a frame of its own - a `style` with a border,
  which is merged over the plot's ground field by field, so a border alone is a frame - gives itself
  room with `box.padding` rather than drawing its title on that border.

`aspect` holds the plot's height over its width in either direction - a room too tall shortens the
plot, a room too wide narrows it - and centres it in the room.

## Scales

Four kinds, and each is a **pair** of functions - `scale_project` and `scale_invert` - because
every interactive feature is on the inverse side: the crosshair's read-out, the nearest-sample
pick, a box zoom's new domain, a brush's range, a drag of an axis.

| kind | domain | notes |
|---|---|---|
| `linear` | `domain_minimum` .. `domain_maximum` | the default |
| `logarithmic` | the same, both positive | a domain touching or crossing zero is refused; `scale_project` answers NaN off the axis rather than an end that would look plausible |
| `time` | `time_minimum` .. `time_maximum`, **int64 nanoseconds** | a float64 carries 9.0e15 of integer resolution against a modern epoch of 1.8e18, so the low bits would be gone before anything was drawn |
| `band` | `count` slots | `scale_band_position` / `scale_band_at` are exact inverses over the whole range, padding included |

A scale built by hand goes through `scale_linear`, `scale_logarithmic`, `scale_time` or `scale_band`, and
`scale_valid` says whether its domain and its range are usable. `scale_nice` rounds a fitted domain out to the
ladder's rungs; `scale_pan` and `scale_zoom` move
a domain without touching its range, and the zoom **holds the value under the pointer fixed** -
which is the whole specification of a wheel zoom and what its case asserts.

## Ticks, and the calendar

A ladder is chosen for the **points available**, not for the domain, so an axis 80 points wide and
one 800 points wide over the same values get different rungs and neither is crowded. `scale_ticks` writes
them as `tick_t`s - each projected, `major` where it is labelled - under an axis's `tick_options_t`.

The value ladder's multipliers are **1, 2, 2.5, 5**. The 2.5 is load-bearing: a range of 0..220
reads far better in 25s than in 20s or 50s, and a ladder that leaves it out produces axes with four
labels where seven would have fitted.

**The time ladder steps the calendar**, and this is the part that is pyco base's rather than
arithmetic anyone would write. Above a second its rungs are calendar steps: a month rung goes
through `date_time_add_months` (which clamps the day, so 31 January plus a month is the end of
February), a week rung starts on the ISO week's Monday, and a day rung steps civil days - never by
adding a fixed span of nanoseconds to the previous tick, which drifts an hour twice a year and then
keeps drifting. `date_time_t` is a civil calendar with exact arithmetic that never reads the process
locale; a chart built on `strftime` inherits the locale and the TZ database instead.

Labels are **contextual**: the first tick of a larger unit carries that unit's name and is `major`,
so a day rung labels `12` and names the month only where it changes. The scale carries its own UTC
offset (`scale_t::time_offset`), so a golden page pins it rather than reading the machine's.

A value axis's labels carry the **axis's own words**: `decimals` where it states them - else
`scale_label_decimals(step)`, the places a step wants so every label is one width - and `unit`
after each, one space on - what its read-out and the tooltip say, so an axis speaks with one voice.
A time axis takes a `ticks.format` pattern (`"ddd D."`). A value axis has none, and that is the
design: the library has a pattern language for dates and none for numbers, and a value axis says
its numbers through `decimals`, `unit` and `ticks.si`. An app's own text for an axis number
("$1,234") is the one thing missing - `chart_format_t` is the tooltip's alone - and a per-axis
value formatter would be where any number pattern belongs.

**`ticks.si` folds thousands into k, M, G**, and a folded label has the **step's places in its own
unit**: a 2 500 step labels 0, 2.5k, 5.0k ... 12.5k, every k label one place wide
(`scale_fold_decimals`). The fold used to take one place below ten and none above whatever was
asked, so 12 500 on that step was written "13k" and the axis's own `decimals` reached no folded
label at all; now `decimals` is the folded number's places, as everywhere else it is the label's.
The read-out and the tooltip fold too - they said 12500 at the pointer of an axis labelled 12.5k -
and **without rounding**: the unfolded precision with the point moved, the zeros the move brought
in dropped, since the axis's coarser places would write 12 500 on a 3 000 step as "12k".

A **band** axis's labels are data, not numbers, so the caller supplies them
(`axis_options_t::names`) and the scale never has to have an opinion about text. Every band is a
tick, thinned only where its names would collide, **measured along the axis** - the widest name
across x, a line of them down y - where the value ladder's forty points, which say how dense
*numbers* should be, dropped weekdays down y that fitted and let long names across x run into each
other. The thinning keeps both ends, and the last band takes the place of the one kept before it
when the two would stand closer than the stride.

## The data seam

pyco base never owns a copy of a series and never allocates one. A channel is a pointer, a stride and
a type - the vertex-attribute model, chosen for the same reason `graphics` uses it - so an app with
an array of its own structs passes `{&items[0].timestamp, sizeof(item_t), data_type_t::int64}` and
it is read where it lies. A `document` record's column, a memory-mapped file and a computed value
are all the same call; `series_t::sample` is the escape hatch for data that is not an array at all, filling a
`chart_sample_t` per index.

**The callback door is a whole door.** A sample is read whole and carries every channel - a field
the callback leaves is {}, its x included, and a gantt's row is its `y` - so every mark reads a
channel through one function that asks the callback for a callback series and the memory
otherwise, and a channel's extent is its sample's field for that channel. Half of it was built: the
extent answered x's for x and y's for every other channel, so a callback series' gantt dates,
floating-bar ends, candle opens and scatter channels were all fitted to its y; and fifteen marks read
y from the channel's memory directly, so a callback pie, stack, histogram, box, heatmap, sparkline
and three marks in space were drawn as zeros. The decimation, the pyramid and the binary searches
want the memory and ask `!series.sample` before they use it. The charts example's gantt reads its
tasks through the door, an end being a start plus a length - which no column of numbers can say.

`series_t::version` is what everything derived is keyed on: the app bumps it when the numbers move.
`series_t::ordered` says x is non-decreasing, which lets the pick binary-search instead of walking -
it is a property of the *data*, which is why it lives there and not on a mark's options.

**Decimation.** Past `CHART_DECIMATION_MINIMUM` a line is drawn as two samples per pixel column -
the minimum and the maximum of those that fall in it, **emitted in the order they occurred**, which
is visually lossless for a line and is what every oscilloscope and audio editor does. Emitting the
minimum first unconditionally makes a peak read as a notch.

## The marks

Thirteen in the plane, five in space, and about twenty options - and the ratio is the point. A type
is a different *mark*; an option is the same mark placed differently, so `chart_bar` alone covers
grouped, stacked, normalized, horizontal, floating, rounded and extruded bars in one function
rather than seven entry points, each of which would be a gallery page for ever.

| | |
|---|---|
| `chart_line` (`line_options_t`) | step (`step_mode_t`: `before` / `after` / `middle`), a monotone smooth, dashes, markers, gaps on a non-finite value |
| `chart_area` (`area_options_t`) | the same, plus a baseline, stacking, normalizing, and a range band between `low` and `high`; an outline only when `width` asks for one - a band's two edges - the library's own commonest area being the fill under a line |
| `chart_bar` (`bar_options_t`) | grouped; stacked and normalized in either orientation; horizontal; floating, from `low` to `high` with no `y`; a corner radius at the bar's free end; and `depth` |
| `chart_scatter` (`scatter_options_t`) | seven marker shapes (`marker_shape_t`), a size channel, a color channel through either ramp, an outline in the plot's ground |
| `chart_histogram` (`histogram_options_t`) | a bin count, a bin width, or Freedman-Diaconis; cumulative; density |
| `chart_candlestick` (`candlestick_options_t`) | five channels a period (`x`, `open`, `y` as close, `low`, `high`); OHLC bars; hollow up candles |
| `chart_box` (`box_options_t`) | quartiles, whiskers at an IQR multiple, outliers, a notch at the median's 95 % interval |
| `chart_heatmap` (`heatmap_options_t`) | a grid over the sequential or diverging ramp |
| `chart_gantt` (`gantt_options_t`) | a bar from `low` to `high` per row - the sample's `y`, else its index - and a palette entry per bar from its `color` channel |
| `chart_error_bars` (`error_bars_options_t`) | a decoration over another mark, absolute or relative; `horizontal` is the swap a horizontal bar makes, so it takes the bars' own series |
| `chart_reference` (`reference_options_t`) | a line or a `band` at a value, dashed by default because it is not data; its label flips to the other side of the line when its own would leave the plot |
| `chart_pie` (`pie_options_t`) | sorted slices, a `hole` for a donut, an `other` bucket past `maximum_slices`, and each share written where its ink fits the slice |
| `chart_sparkline` (`sparkline_options_t`) | not a chart at all: no axes, no legend, no gestures, sized by the box it is given |

Three of the options are opinions rather than settings, and they are worth knowing:

- **A mark whose length is its value holds its own value axis at zero**, and the fit cannot turn it
  off: a bar's (x under a horizontal one, y2 under a secondary one), a histogram's, an area's. A
  bar's length *is* its value, so an axis starting at 40 would draw 41 as ten times the height of
  40. A floating bar and a range band are spans, low to high, and force nothing - zero under either
  squashed it against the top of the plot. Setting `minimum` outright still works - that is an
  explicit choice rather than a fit.
- **`scatter_options_t::size_channel` maps the marker's area**, never its radius. A radius mapping
  makes a value of 4 look sixteen times a value of 1.
- **`bar_options_t::depth`** draws the extrusion with the measurement taken from the **front face**:
  the bar's height is exactly what the scale says and the top face is drawn above it rather than the
  bar being shortened to make room, so two equal values are two equal front faces wherever they sit.
  What it still costs is that a tall bar's top face occludes the one behind it. It is off by default.

A few more are rules rather than settings:

- **A mark is fitted to what it draws.** A floating bar and a range band are low to high and draw no
  `y`, so neither is fitted to one - a callback series carries every channel, and a `y` it left at
  {} pulled zero into a span's axis - and a gantt is fitted over its bars by the function that places
  them, so a bar the fit has not seen is never drawn.

- **A normalized stack is a share of 100** at each place, so its axis is a percentage and
  `unit = "%"` says so. It is fitted once every mark is in, since a share is of the final total - it
  was fitted to the raw totals and drawn in shares, flat against the foot of the axis. A horizontal
  stack is a stack too.
- **A bar's corner radius rounds its free end**: its value's end, away from the baseline - right of
  a horizontal bar, under a negative one - both ends of a floating bar, and in a stack the last
  layer's alone, the layers under it meeting square.
- **A gantt's rows are on y.** A sample's row is its `y` where the series has one - several tasks may
  share a resource's row - else its index; on a band y axis a row is a band, named by the axis's
  names, and on a value axis a unit of it, padded by half a row at either end so the first and the
  last bars are whole. The drawing and the pick share one function for a bar's place.
- **An edge over a mark's own fill** is drawn where it can be seen: a marker's `outline` in the
  plot's ground, which parts two markers lying over each other on every preset, and a wireframe over
  faces in space in a tone of each face - darker on a light one, lighter on a dark one. Both were the
  series' own color, which is the fill itself.
- **A diverging channel is two slopes meeting at zero**: zero is the neutral color and each side runs
  to its own end of the domain. Mapped linearly, a domain from -10 to 50 drew 20 as neutral and 0 as
  blue.
- **A slice's label is written where its ink fits the slice**, tried at a few depths - the middle of
  the ring first, then out and in, since a wedge widens outward - and a slice too narrow carries
  none. Fitting the slice's arc against the label's height put "Docs 5%" on a slice as wide as one
  line is tall, over its neighbour's.

**Every fill is one ribbon** (`ui::add_ribbon`): an area is its line over its baseline, a range band
its high over its low, a stacked layer its tops over the layer beneath, a sparkline's area its line
over the element's foot, a pie slice its arc over its centre and a donut's slice its outer arc over
its inner one - and a notched box its right side over its left. One ribbon means the sides two
pieces share are drawn hard and only the fill's own outline is feathered, so a translucent fill has
no seam anywhere in it. A fill drawn as a convex polygon per piece has a hairline at every piece on
the gpu, where each quad is its own instance - the donut did - and the software backend fills a run
of quads as one path and cannot show it. Three things follow from the ribbon rather than from each
mark: a line that crosses its baseline between two samples is split at the crossing rather than
drawn as a bowtie; a step's jump is cut rather than drawn twice; and a gap - a non-finite sample -
ends one run and begins the next, unless `connect_gaps` is set, which joins the **fill** across the
hole as well as the line. A pie of one share is a ring closed by copying its first point, never by
computing the angle two pi again, which lands a few bits away and would leave the join an outline.

## Interaction

`chart_options_t::interactions` is a mask of `CHART_PAN`, `CHART_ZOOM`, `CHART_BOX_ZOOM`, `CHART_BRUSH_X` /
`CHART_BRUSH_XY`, `CHART_AXIS_ZOOM`, `CHART_RESET` and `CHART_WHEEL_ZOOM`; `CHART_INTERACTIVE` is the usual set - pan,
zoom, box zoom, axis zoom and reset. What a gesture did this frame is `chart_t::event`, a `chart_event_t`: a domain
changed, a brush moved or ended and its span, a legend entry toggled, a click, a context menu.

| gesture | what it does |
|---|---|
| **Control or Super** + wheel | zoom about the pointer; the value under it does not move |
| ... with Shift | narrow the zoom to x; with Alt, to y. Neither is the gate - Control and Super are, so they cannot also mean an axis |
| pinch | the same zoom, ungated: two fingers on a trackpad are unambiguous |
| bare wheel | **scrolls the page**, not the chart - see below |
| drag | pan - absolute travel from the press against the domain the press began in, never accumulated deltas |
| drag with Shift or Alt | box zoom |
| double click | reset to the fitted domain |
| hover | the crosshair and the pick |
| click a legend entry | toggle that series; Shift isolates it - unless `legend_options_t::no_interaction` |

**The bare wheel is deliberately not a zoom.** A page of charts that each swallow the wheel cannot
be scrolled at all, which is the convention every embedded map and dashboard settled on for the
same reason: the wheel scrolls the page, and Control or Super with it zooms what is under the
pointer. `CHART_WHEEL_ZOOM` opts back in, for a chart that owns its space - one filling a panel, a
dashboard tile - where there is no scroll behind it to starve. Underneath it is
`item_options_t::wheel_modifiers`, which any control that zooms inside a scroll container needs.

**Under `CHART_WHEEL_ZOOM` (and `CHART3_WHEEL_ZOOM`) only a mouse's notch zooms bare.** The chart
keeps its gate and lets a notch through it (`item_options_t::wheel_notched`), so a trackpad's
two-finger pan - which arrives as the wheel - a Magic Mouse and momentum go on to whatever scrolls
behind the chart, exactly as without the flag. Which wheel is a notch is the platform's answer where
it gives one (macOS) and the core's inference where it does not (docs/ui.md, the wheel's gate under
"The tree"). A pinch
and Control or Super with the wheel zoom with any device, flag or none.

The gestures are resolved in `begin_chart` against **last frame's** scales, which is right rather
than a compromise: the core resolves input at `begin` against the previous frame's tree, so the
pointer position is a position in the plot as it was last drawn, and last frame's scales are exactly
what turn it back into a value. The new domain goes into `chart_t`'s view and `end_chart` resolves
the axes with it, so a pan moves the chart in the frame the pointer moved.

**The library persists nothing**: `chart_t::view_*` is the domain a gesture left, for an app to
write out and read back as it does a dock layout or a theme; `chart_reset_view(&chart)` goes back to the fitted
domain, as a double click does.

## The pick

**Every mark answers the pointer**, and there are two ways it can. A line and a scatter are picked
by **distance**, because a sample there is a point and the nearest one is the answer. Every other
mark draws an *area* - a bar, a bin, a candle, a cell, a row, a slice - and those are picked by
**containment**: the one the pointer is inside, which is exact and is what a reader means by
hovering it. A bar's rectangle includes its group's column and its stack's segment, so the pick
names the segment under the pointer rather than whichever was drawn last, and a pointer above a
bar's top is inside no bar at all.

**An error bar is a point where its drawing puts it**, and its ends are where its drawing ends it -
one answer each, shared by the drawing, the fit and the pick (the `_bar_geometry` rule again). The
fit used to read `low` and `high` as absolute values while the drawing read them as offsets under
`relative`, so a whisker could run out of the domain fitted to hold it; the pick projected the
sample, which on a band axis is the band's start and half a band from the whisker over its bar; and
`horizontal` was read by nothing, its error drawn up and down and fitted on the wrong axis.

The marks whose sample is several numbers say all of them - a candle is four, a box is five - since
showing one would be choosing arbitrarily which the reader wanted. A **span** says its two ends,
"low - high": a floating bar, a range band, an error bar and a gantt's bar, where the first two
said a `y` they need not have and so read "0". A mark with an area answers alone; the *shared* form
is for a line's x, where every series genuinely has a value at the same place.

**A point is picked where it is drawn**: a stacked layer at its top and a range band at the middle of
its span, the ring standing there too. Both were projected at their own `y`, so a stacked layer was
picked at its own value, under the layer it is stacked on, and a band with no `y` at the foot of its
axis.

`chart.picked`, a `chart_point_t`, is the sample nearest the pointer, by `chart_options_t::pick` (a `chart_pick_t`:
`automatic` is `nearest_x` for a line or an area and `nearest` for everything else). For a series the caller has marked
`ordered` it is a binary search on x with a **neighbour correction** - the search lands on the first
sample at or past the target and the one before it may be nearer - and for a cloud it is the nearest
in pixels. The pick is resolved against the decimated picture and then refined to the true sample
inside the column it landed in, because picking against the decimated series alone snaps to whichever
extreme survived, which is wrong precisely when a person has zoomed in to inspect a spike.

## The numbers

Without them a reader is left measuring a mark against a grid line by eye, which is the whole
reason a chart has a crosshair - so the numbers are the **library's**, formatted by the axes that
already know the domain, the ladder and the precision.

- **`chart_options_t::crosshair`** draws the pointer's two guides. **`readout`** adds a boxed number
  against each axis *at the pointer*, and it is opt-in rather than part of the crosshair: a read-out
  says where the cursor is, which is a different question from what a mark says, and on a chart
  whose pick snaps the tooltip is the more useful of the two by a distance.
- **`chart_options_t::tooltip`** (a `chart_tooltip_t`) is the sheet at the picked sample. `automatic` - the default -
  shows every series' value at the picked x when the pick is on x and more than one series is
  drawn, and the picked series alone otherwise. A **shared** tooltip is what a multi-series
  crosshair is for: the question is "what was everything doing here", not "what is this dot".
- **`axis_options_t::unit`** follows every tick label, read-out and tooltip value one space on
  ("ms", "%"), and `decimals` overrides the ladder's own precision on all three. Those two cover
  nearly everything an app would otherwise format itself.
- **`chart_options_t::format`** is the escape hatch past both: a row's text - any row, a mark that
  answers alone included (a bar, a slice, a candle) - returning null to take the default. An app
  overrides only what it must.
- A **zero has no sign**: a value that rounds to zero is written 0, never "-0".
- A mark with **no label** has no legend entry and no tooltip row *among others*. One rule, and it
  is how a caller says "this is a decoration" - the fill under a line, a shadow series - without a
  second flag. A chart where **nothing** is named still answers: the picked mark then states its
  bare number, because a single unlabelled series with its legend hidden is an ordinary chart and
  not a page of decorations.
- A **channel** is stated too. A bubble's area *is* a value and a marker's place on a ramp *is* a
  value, so a tooltip that gave x and y alone left unsaid the one quantity the mark was chosen for -
  the same reason a candle says four numbers and a box five. `scatter_options_t::size_label` and
  `color_label` name them ({} = "size" and "color", which describe the mapping and not the
  quantity); their precision comes from a ladder over the channel's **own** extent, since a channel
  is on no axis and y's decimals describe a different quantity's roundness.
- On a **time** axis the read-out's pattern follows the span, for the same reason the tick ladder's
  rung does: a read-out to the second over a year of data is noise, and to the day over an hour of
  it says nothing.

Where the pick snapped, the read-out shows the **sample's own** value rather than re-inverting the
pixel it was drawn at: a position is a float32 and a round trip through one lands a rounding away,
which on a calendar axis is a whole day - so the read-out and the tooltip's heading would disagree
about the date.

## A synchronised crosshair

`chart_options_t::probe` (`chart_probe_t { set, x, nanoseconds }`) puts the crosshair and the pick at a value rather
than at the pointer - on a
band axis the band it names, at its centre, where the band's tick and every mark on it stand. One
probe driving several charts is exactly what a dashboard's synchronised crosshair is - hover one
panel and every other shows its own value at the same x, which is what a reader comparing two
series in two panels is actually doing. It is also the only way a headless run pictures a crosshair
at all, since it has no mouse to rest anywhere.

## In space

`begin_chart3` / `end_chart3` with an orbit camera, over the caller's `chart3_t` and a `chart3_options_t` whose
`interactions` are `CHART3_ORBIT`, `CHART3_ZOOM` and `CHART3_WHEEL_ZOOM` (`CHART3_INTERACTIVE` the first two). Five
marks: `chart3_surface` (`surface3_options_t`), `chart3_scatter` (`scatter3_options_t`), `chart3_bar`
(`bar3_options_t`), `chart3_line` (`line3_options_t`), `chart3_mesh` (`mesh3_options_t`).

It is projected on the **CPU** and emitted as ordinary quad records rather than rendered by
`graphics` into an offscreen texture. A graphics-backed chart would be the one component that does
not work in the `nographics` build - and a pure-UI tool is exactly the kind of application that
wants a chart - it would need a render target, a pass and a pipeline per chart where every other
component owns no resource at all, and it would be drawn at a different moment from the rest of the
frame, so a golden image would compare two different things. The ceiling is lower, tens of thousands
of faces rather than millions, and that is the right ceiling for a chart.

**Orthographic by default**, and not as a styling choice: under perspective two bars of equal height
at different depths are drawn at different heights, so a reader cannot compare them - the extruded
bar's defect in the one place it would be unavoidable.

Orthographic projection is **distance-independent**, so `camera3_t::distance` is turned into a
magnification at the projection rather than moving the eye and changing nothing. A zoom that only
moved the eye is invisible - rotation works and zoom does nothing - and a case asserting the
distance *field* cannot see it; the case asserts `chart3_project` moves. A **perspective** camera's
distance is already in its depth, so it takes no magnification: its field of view spans the plot's
smaller side, as a camera's frame does. It took both, and a scale halved again, so its scene came out
at under half an orthographic one's size and zoomed with the square of the distance.

**An axis in space** (`axis3_options_t`) says what a plane's axis says that space can: a name, a
unit and decimals on its labels, a held domain, how many labels and the thousands folded, or nothing
at all with `hidden`. The plane's other fields mean nothing here, and `reversed` is not offered: one
axis turned round mirrors the scene, and the lattice's walk from back to front assumes each index
grows with its coordinate. A chart in space has the plane's **legend**, taken from the side of the
room, and its frame - `style` and `box_options.padding` - as the plane's does.

**The axes' words stand on the edges nearest the eye** and are drawn after the marks: x's under the
bottom edge on the eye's side of z, y's under the one on its side of x, z's up the vertical edge at
the box's left silhouette, and each name beyond its labels at its edge's middle - z's over the top of
its edge. They stood on the edges *away* from the eye, the comment saying nearest and the sign the
opposite, so a scene of any height covered them. They are billboarded, placed on the screen a gap
clear of their edge's drawn line, and a word that would overlap one already placed or leave the room
is left out - the names first, then z's labels, which are what the chart measures. And the scene is
**fitted to leave them their band**: the box's bounding circle plus the words' band fits the room,
so at the camera's own distance every word fits however the box is turned, and a room with band to
spare is not inset at all.

**A surface of edges alone is colored by its channel**: with no faces the edges are the mark, in the
mark's color - the channel's where it has one, which they ignored. Over faces a wireframe is a tone
of each face, pushed 30 % of the way to black over a light one and a quarter of the way to white over
a dark one: a dense surface is mostly edges, and pushed further they were the surface.

**The drawing order is not one algorithm.**

- A **lattice** (a surface, a bar field) needs no depth sort at all. The camera's octant picks a
  corner and the grid is walked with each direction reversed or not according to it, so every cell
  is drawn after everything behind it by construction: `O(n)`, no comparison, no allocation. A
  centroid sort here is not merely slower, it is *wrong* - two adjacent quads of very different
  slope can sort the wrong way round, which shows as a tear along a ridge.
- **Points** sort by depth, which is exact for them: they have no extent to interpenetrate.
- A **supplied mesh** sorts by centroid, and the limitation is stated rather than hidden: two
  triangles that pass through each other have no correct order at all.

Shading is one color per face against a **fixed** light. Fixed, so that rotating a chart does not
change what its colors mean: a light that moved with the camera would make the same face a
different color at every angle, which for a chart is a lie.

## The theme

`theme_t::chart`: the plot ground, the grid (`border`, never `divider` - that is every preset's
`background_recessed` value, so a grid line drawn in it is invisible on the light presets), the axis
and its labels, the crosshair, the brush, a twelve-color categorical palette and the sequential and
diverging ramps. Twenty-six keys under a `chart` group in a theme file.

The palette is picked in OKLCH against each preset's own ground and **measured**, not eyeballed -
`table_stripe` is the cautionary tale. `test_ui_chart_theme` asserts, per preset, a contrast of 3
against the ground, a perceptual distance between every pair, and the first eight separated under
simulated deuteranopia as well.

**Eight is the honest limit for color alone.** Past eight, no arrangement of twelve stays distinct
for a dichromat, so a chart with more than eight series should vary its markers or its dashes too -
which is also why a thirteenth series repeats the palette rather than inventing a color nobody
could tell from the first twelve. `chart_series_color(context, index, &dashed)` says when it has
wrapped, and `chart_sequential(context, t)` / `chart_diverging(context, t)` take a value through the two ramps.

## Writing your own mark

`chart_custom(builder, chart, draw, user_data, options)` - `chart3_custom` in space - runs the callback inside
`end_chart`'s draw phase, with the fit and the ticks settled and the frame's clip in force - the shape
`virtual_t::declare` and `code_section_t`'s declare callback already use. Inside it, `chart->plot`
and `chart->x` / `y` / `y2` are resolved, and `ui::add_convex`, `ui::add_ribbon` and `ui::add_mesh`
are there for anything the built-in marks do not cover. Its `custom_options_t` gives it a legend entry and a color,
and what it adds to a fitted domain - nothing, unless `has_extent` says so.

`examples/charts` draws every mark and every variation on one scrollable page, and carries a violin
plot written that way: it needs a kernel density estimate (which
pyco base does not have and will not add), a mirrored filled outline, the chart's scales, a legend
entry and a pick, and it comes out themed, inspectable and hit-tested like the thirteen that ship.

## What is not here

No radar, treemap, sunburst or sankey: each is its own layout problem over its own data shape, and
the frame buys them nothing but the palette. No statistics module - the binning, the quartiles and
the KDE in the violin example are the arithmetic of the marks that need them, and a regression, a
smoothing filter or a confidence band is the app's. No vector export. No chart description format.
