# ui

pyco base's own immediate-mode UI: an engine and a component library on it, in one namespace.

1. **The engine** - an element tree declared per frame, a flex-style layout solver over it, an
   interaction model with the rules written down, a render buffer drawn either through
   `graphics` (the `gpu` backend: signed-distance quads inside the caller's frame) or through
   `shapes` (the `software` backend: a CPU rasteriser, no graphics context), a text stack
   (`pyco::text`: faces, shaping, line breaking, an editing core good enough for a code
   editor) and an inspector over the whole of it.
2. **The theme** - a struct of tokens every pixel is derived from, round-tripping as `.pdoc`.
3. **The components** - the styled controls, built on the *public* engine and nothing else: a
   button is `item()` plus a `style_t` plus the render buffer, and an app writing a control of
   its own has exactly the same surface.

Every call takes the `builder_t` it records into, the way every graphics recording call takes a
`commands_t`. There is no current context, no current window and no current builder, on any
thread. `ui::context_t` is what `create` / `destroy` / `begin` and the theme and render calls
take; `ui::begin(panel)` returns the builder and `ui::end(frame)` closes it.

```cpp
ui::context_t panel = ui::create({.graphics = gpu, .window = window});
...
// in the app's frame, which application::run calls
ui::builder_t frame = ui::begin(panel);
if (ui::button(frame, "OK", ui::button_kind_t::primary)) { ... }
ui::end(frame);
// ... the app's own pass ...
ui::render(panel, commands); // or ui::present(panel) on the software backend
```

`pyco-base-tests` exercises the tree, the solver, the render buffer, the interaction model and
every component's maths headlessly; `pyco-ui-tests` compares fifteen golden pages against both
backends. The call surface is listed in `api.md`; this document is why it has the shape it has.


## The engine

The order below is the order a frame goes through: the tree it is declared into, the solve over
it, the style it is painted with, what that becomes in the render buffer, and how the next
frame's input is resolved against it. Then the inspector, which is all of that used on itself.

### The tree

**Every function takes what it records into.** `ui::begin(context)` returns the
frame's `builder_t`; every declaration takes a builder first, the way every graphics
recording call takes a `commands_t`, and `end(frame)` closes the frame. There is no current
context, window or builder on any thread.

```cpp
ui::context_t panel = ui::create({.allocator = &allocator});
ui::builder_t frame = ui::begin(panel);
ui::begin_box(frame, {.id = "Toolbar"});
ui::box(frame, {.id = "Save"});
ui::box(frame, {.id = "Open"});
ui::end_box(frame);
ui::end(frame);
```

**Elements.** A frame is one array of elements in the frame's arena, appended in declaration
order and linked explicitly - parent, first and last child, next sibling, the root the element
belongs to, its depth - so a subtree is never assumed to be a contiguous range. A popup, a
tooltip or a menu is declared inline, right after the item it belongs to, and is a root of its
own: it keeps the element it was declared in as its parent (its id path and its scope come from
there) but sits outside that element's child chain and is laid out and drawn as a separate
tree. Children are declared inside their parent's `begin` / `end`, always; there is no way to
add a child to an element that has been closed. `end` derives the two walks every later pass
iterates - a preorder (every parent before its children, siblings in declaration order, the
frame's tree first, then each floating root's) and its reverse - in one pass over the links, so
nothing in the core recurses. `current(frame)` is the innermost open container, `last(frame)`
the element most recently declared, closed or spliced (a tooltip's or popup's anchor).

**Ids** are 64-bit hashes of the path: `hash_combine(parent, hash_text(id))` for a string,
`hash_combine(parent, hash_key(key))` for a key - both in that order when a box has both -
where `parent` is the id of the nearest ancestor that has one. An anonymous box does not
break a path; the frame's root seeds with `frame_seed` - 0 in a context in no share group - a
part's root with its mount id, and a box with an `id_root` with that. So an id is
the same wherever the element lands in the array and changes only when its ancestry of named
elements does: imgui's ID stack, without the stack. There is no `##` convention - two
elements with one id in a frame are a `duplicate_id` diagnostic, and the fix is a `key` on
the row's box. `id(frame, "Save")`, `id(frame, key)` and `id(frame, pointer)` give the id an
element declared *now* would get, for a job's mount point, a popup's anchor or a focus request
that needs it before the element exists. Collision is treated as impossible and never handled.

**Scope: inheritance folded at declaration.** The properties that cascade from ancestors to
descendants - `disabled`, `forced_state`, `control_size` now; the text face and size, the text
paint and the opacity when the style stage lands - are not resolved in a pass after
declaration, because a component needs them *while* it declares. A box that sets one pushes a
scope record derived from the current one, its end pops it, and every element records the
scope it was declared under; `scope(frame)` is what an element declared now inherits.
`disabled` is sticky (a descendant cannot enable itself again), `forced_state` `automatic`
means inherit, and `control_size` (`control_size_t`) `normal` on a box means inherit too - `push_control_size`
and `push_forced_state` set their property outright by opening a *scope element*, a container
with no layout of its own that `pop_*` closes, so a pushed value cannot leak past the subtree
it was pushed in. A mismatched close (`end_box` on a pushed scope, a pop on a box, an end with
nothing open) is an `unbalanced` diagnostic; the element is closed either way.

**Frames and arenas.** The context owns two frame arenas and alternates them. A frame's data -
its tree, its scopes, its diagnostics, and the arenas of the parts spliced into it - stays
addressable through the whole of the next frame (input is resolved against it, the inspector
walks it) and is released when that frame ends. Strings a caller hands the tree (a box's id,
later a label or a formatted text) are copied into the builder's arena at declaration; the
caller's buffer is free when the call returns. In a steady state nothing allocates per frame:
the arenas keep their blocks, and `pyco-base-tests` runs a hundred frames on a tracking
allocator to prove it.

**Parts: subtrees on any thread.** `begin_subtree(context, mount_id, scope)` starts a
detached tree on the calling thread - a jobs worker building a HUD while the game simulates -
whose root takes `mount_id`'s place (`mount_id = id(frame, "hud")` on the main thread) and
inherits `scope` (`scope(frame)` at the mount point). One thread per part at a time, the same
discipline as a `graphics::commands_t`. `end_subtree` makes it spliceable; `splice(frame,
part)` on the main thread, inside `begin` / `end`, makes it the next child of the frame's
current element: the part's element array is appended with its indices rebased - parents,
children, siblings, roots, depths, scopes - in one memcpy plus one fix-up pass, and nothing
else is copied, because its ids were seeded from the mount id at declaration and need no
fix-up. A part can be spliced once, only into the context it was begun on, only after
`end_subtree`; anything else is an error and a no-op. A part is for the frame that is open when
it is begun (between frames: the next one); one never spliced by the begin after that frame is
dropped there, with an `unspliced` diagnostic - a job that missed its frame is a scheduling
fact worth seeing. Part arenas come from a pool in the context, `MAXIMUM_SUBTREES_PER_FRAME`
per frame (twice that many exist, since a spliced part's arena stays with its frame's tree
through the next frame), taken under the context's one mutex in `begin_subtree`; a job's
`allocator_temporary()` is never used for tree data.

**The state store.** Persistent per-id data a component keeps between frames when the caller
does not own it: a scroll offset, a calendar's view month, an editor's buffer while a field is
focused. Caller-owned state (`dock_t`, `tree_t`, `properties_t`) stays caller-owned. A kind is
registered once, on the main thread before the first frame - `register_state(context, "scroll",
sizeof(scroll_t), alignof(scroll_t), state_lifetime_t::persistent)` - and then:

- `state(frame, id, kind)` is the snapshot as it was when `begin` ran: `const`, valid until
  `end`. There is no non-const read; the type carries the rule. **After the builder's own
  write of the pair, it answers that write's copy**, and after its release null:
  the copy owns what the entry owns - a code view's line map, a diagram's lists - so once the
  copy regrew or freed one, the snapshot names freed memory, and a reader door called after
  its component would follow it. A `frame` kind answers the snapshot always: it is the frame
  before's word. A part is a builder of its own, so a frame's read after a part's write still
  answers the snapshot.
- `write_state(frame, id, kind)` hands back a copy in the builder's arena (of the snapshot, or
  zeroed when absent) to fill in. `end` applies writes in submission order - the frame's own,
  then each spliced part's in splice order. **A second write of one id and kind in a frame is
  handed the first's copy**: one copy, one owner - two declarations of one id (a
  caller's error the frame says, `duplicate_id`) share what the first made, and nothing is made
  twice or freed twice; the last bytes written land. A `release_state` ends the frame's copy: a
  write after it **starts zeroed** - never from the entry, whose release hook runs over what it
  holds at `end` before that write lands. A part is a builder of its own and keeps its own
  copy, so across a part and its frame the later lands. A part's writes land through its splice,
  never while it is built; an unspliced part's are dropped with it.
- `release_state(frame, id, kind)` is applied at `end` too.
- A `persistent` entry lives until released or the context is destroyed: a hidden dock tab's
  scroll offset has to survive not being declared. **A container whose owner keeps its position
  itself** says so (`box_t::scroll_while_declared`): its offset entry goes with the
  element, as a `while_declared` entry does - a code view keeps its top line and puts the container
  back there, so an id used once is not an entry for ever and a new element under an old id does
  not inherit an offset. The sweep asks the declaring element at every end, and the flag lives on
  the store's own record of the entry, not in the offset's bytes, which are compared at every write. A `while_declared` entry is released by
  `end` when no element with its id was declared that frame: an editor's buffer belongs to a
  focused field, and a field that vanishes with its dialog must not leave the buffer behind.
- A `frame` entry is **a frame's word to the frame after, and no state**: kept
  through the frame after the one that wrote it and gone then unless written again, needing no
  element under its id. Writing, making and dropping one asks for no frame - which is what it is
  for: what a list writes down of the rows a frame declared, in the frame's own memory, is read by
  the frame after and is other bytes every frame. What such an entry says is read only where input
  or the solve already brings a frame; a component that draws differently by it in a frame with
  no input asks for that frame itself.
- **An entry's bytes are what the next frame reads, and they are compared** where a write lands -
  other bytes are a reason for the next frame. A cache is not what the next frame reads: it lives
  behind a pointer the entry owns, made with it and freed by its release hook, as an editor's
  laid-out lines and the code view's find walk do.

Interaction results are not in the store: they are resolved per frame into the frame arena
(the interaction stage), and the few things that persist between frames are one fixed struct
in the context. A store entry per button ever seen would have grown without bound.

**Diagnostics.** A mistake a frame can contain - a duplicate id, an unbalanced begin / end, an
unspliced part, later an anonymous item, a meaningless alignment, or a layer opened that nothing
ever declared - is recorded on the frame
as `{kind, element, message}`, read back with `diagnostics(context, &count)` (the most recently ended
frame's, shown by the inspector's Warnings pane), and logged through `set_error` **once** when
it first appears, deduplicated by kind and element name, never every frame. A real failure - an
invalid handle, a part spliced twice - is `set_error` as everywhere.

A **component** records one with `diagnose(builder, kind, message)`, against no element: a
component's own problems are about what it was *asked for* - a data grid given a freeze and a
split on one axis, two of its merges over one cell - rather than about an element of its tree,
and pointing the inspector at one of its own boxes would say less than nothing. There is
deliberately no second diagnostic channel for components: `diagnostic_kind_t` is one enum with no
component prefixes, so a component that needs a kind adds a value to it rather than a mechanism
of its own, and the inspector's pane goes on being the one place to look.

**A modifier-gated wheel is a claim.** `item_options_t::wheel_modifiers` says an item takes the
wheel only while one of those modifiers is held - the convention every embedded map and dashboard
uses, so a page of charts stays scrollable. While they *are* held it is offered the wheel **before
any scroll container inside it**: the modifier is saying the gesture is a zoom rather than a
scroll, and the ordinary walk (item, then container, at each node outward) would give it to a
container that happens to sit deeper - which is every component whose panes are scroll containers
inside its own item. An ungated wheel is unchanged and still loses to a deeper container. The claim
**stops at the layer it was over**, like every other wheel: a parent chain runs *through* a
floating root by design, so without that break a Control+wheel with the pointer on an open menu
would reach the item behind it.

**A content extent that follows the view has to stop while the bar is dragged.**
`scroll_dragging(builder, id)` answers whether a person's hand is on that container's own bar - a
thumb picked up, or a track paged. A component whose content extent is derived from where the view
*is* (a data grid's bars span what its sheet holds, not the million rows it addresses) needs it,
because a thumb writes the offset from an **absolute** fraction of its track: an extent that
followed the thumb would shrink under the pointer, the fraction would resolve to a smaller offset,
and the thumb would run away downwards once a frame, all the way home. A track is the core's own
element and a component never sees the press, so nothing else can answer it.

**...and `wheel_overflow` is the other half of the gate.** It says the wheel no scroll container
*inside* the item could use reaches the item as well, gate or no gate - the shape a surface has when
it can always go further than its own bars describe. A data grid's bars span what the sheet holds,
forty rows of a million addressable, so its panes are bounded by exactly that and a notch at the
foot of the bar is declined by the pane, walks out to the shell and scrolls the sheet there, with
the bar rescaling to follow. The two are different questions - "with the modifier this gesture is
mine" against "what the containers could not use is mine" - which is why it is a second flag and
not the gate loosening: a gated item is skipped by the ordinary walk *on purpose*, and that is what
keeps a page of charts scrollable. Declare it only where there really is more, or the wheel never
reaches the page the item sits in.

**...and `wheel_notched` is the third: a mouse's notch through the gate, and nothing else.** A view
that zooms on the bare wheel - a canvas, a waveform, a chart that owns its panel - keeps its gate
and lets a **notch** through it, exactly as an ungated wheel would reach it (so it still loses to a
scroll container inside the item). Everything that is not a notch meets the gate and walks on: a
trackpad's two-finger pan, which *is* the wheel, pans what the item sits in or the item's own
container; so does a Magic Mouse; and so does momentum. Control or Command with the wheel, and a
pinch, zoom with any device as they always did. The five `*_WHEEL_ZOOM` flags are this option and
nothing else - they once cleared the gate outright, which turned a laptop's pan over such a view
into a zoom a step at a time, and their documentation said to set them only where the pointer is a
mouse, which no app can know.

What a notch *is* is one answer, which `smooth_wheel` reads as well. Where the platform says what
made a wheel event - `application::event_t::wheel_source`, which macOS fills from AppKit's own
report on the scroll - that is the answer. Where it does not - every other platform, and a wheel
event a program pushed itself - the core infers: the delta is a whole number of notches **and** no
fingers are on a trackpad, two signals that have to agree because the cost of a wrong answer one
way (a zoom step in the middle of a pan, lag on a gesture a person's fingers are still making) is
far worse than the other (a notch that scrolls, a notch that steps instead of gliding). The
inference is wrong for a Magic Mouse, which has no fingers on a pad and moves whole points often
enough, and for momentum, which has no fingers on anything - which is why the platform's word wins
wherever there is one. A frame's wheel is one sum of its events, so its source is theirs folded:
continuous if any was, notched only if all were, otherwise the inference about the sum.

**Debug information.** Every element records a `name`: the component that declared it, or for a
bare box its id string or `"box"`. In debug builds it also records the caller's file and line:
every entry point takes a trailing `source_t source = here()`, and `here()` is
`__builtin_FILE()` / `__builtin_LINE()` as default arguments, which evaluate at the call site -
the one place the preprocessor is genuinely required. A component passes its caller's source
through `box_t::source`. Release builds compile `here()` to `{}`. **An options struct's `source`,
where set, is what the component's elements record** - the same rule for every struct that has the
member, all twenty-nine: the call's own place is what stands where the options name none, so a
component that declares a control on its caller's behalf writes a plain call and hands the place
over in the options.

**Threads.** `begin`, `end`, `splice`, `register_state` and `destroy`: main thread. `begin_subtree`,
`end_subtree` and everything recorded into a part: any thread. `state` from a part reads the
frozen snapshot without a lock - the store is not written between `begin` and `end`. The `tsan`
preset runs a core test that builds eight parts on jobs workers and splices them for a hundred
frames.

### Layout

One layout model for tools and games alike: a box declares how it sizes on each axis, how
it arranges its children and how it aligns them; the solver, run by `end`, measures every
element before it places any, so nothing is ever sized from last frame - no strip reserving
room it measured a frame ago, no popup placed from the size it was allowed last time.

**Units.** The API takes points; the solver produces pixels. A `box_t` records points as the
caller wrote them, the solver multiplies by the context's scale exactly once (`description_t
::scale` or `set_scale`; a game wanting a fixed pixel grid sets 1; a window's content scale
once one is attached), and everything after that - grow, snapping, clipping, hit testing - is
pixels. `pixels(n)` is a length in device pixels for the things that are pixels by nature: a
hairline divider is one pixel on every display. Snapping happens once, at placement: edges
are snapped, never sizes, so two adjacent boxes never open a seam and a run of children never
accumulates rounding; inside a transform root snapping is off. Scroll offsets and virtual
content extents are kept in points, so a scale change keeps every scroll position where it
was.

**Extents.** `width` and `height` are `extent_t`: `fit()` (sized by content: a leaf's
intrinsic size, a container's children), `fixed(points)`, `grow(weight)` (a share of the free
room along the parent's direction, the parent's content extent across it), `percent(fraction)`
of the parent's content box. Each carries a `minimum` and a `maximum` in points that clamp at
every step; a fit extent's minimum is also its floor when a row shrinks it. **A fit child is
held to its parent's width** - along a row by the shrink, and across a column by the same rule:
one wider than the column's content is narrowed to it, or to its own floor where that is wider.
So a column capped by a fit `maximum` - a tooltip's sheet, a menu - wraps a wrapping
child at the cap, and cuts a truncating one there. Widths only, and not inside a box that clips
or scrolls sideways (`overflow_t::clip`, `scroll_x`, `scroll`), whose content is wider on
purpose. `box_t{}` is a
content-sized column; designated initialisers name what differs:

```cpp
// centring a rectangle in a container
ui::begin_box(frame, {.width = ui::grow(), .height = ui::grow(), .align_x = ui::alignment_t::center, .align_y = ui::alignment_t::center});
ui::box(frame, {.width = ui::fixed(120.0f), .height = ui::fixed(80.0f)});
ui::end_box(frame);

// a toolbar row: a growing spacer pushes the trailing group to the far edge
ui::begin_box(frame, {.width = ui::grow(), .height = ui::fixed(40.0f), .direction = ui::direction_t::row, .gap = ui::points(8.0f), .padding = ui::edges(4.0f)});
ui::box(frame, {.width = ui::fixed(50.0f), .height = ui::grow()});
ui::spacer(frame);
ui::box(frame, {.width = ui::fixed(30.0f), .height = ui::grow()});
ui::end_box(frame);
```

`spacer(frame)` grows along the parent's direction and fits (to nothing) across it;
`spacer(frame, points)` is a fixed gap along it. The theme's spacing between two children is
`gap` on the parent, never a spacer.

**Alignment, per axis.** `align_x` and `align_y` say where children go on that axis. Along
the box's direction the whole run is positioned - `start`, `center`, `end`, or distributed
with `space_between` / `space_around` / `space_evenly`; across it each child is positioned on
its own - `start`, `center`, `end`, or `stretch`, which gives a fit child the full extent.
`stretch` along the direction and `space_*` across it are meaningless: the solver reads them
as `start` and records a `meaningless_alignment` diagnostic. Two words instead of flexbox's
`justify-content` / `align-items`, and no "main axis" vocabulary in the API.

**The solve**, per root, each pass O(n) over the derived walk, no recursion. Percentages
resolve against the parent's content box (inside padding); minimum and maximum clamp at every
step; a fit container's floor is the sum (row) or maximum (column) of its children's floors,
so shrink has a floor all the way down.

0. **Measure**: every text leaf is shaped into the storage it reserved at declaration - on the
   jobs workers through `parallel_for` when the context has a `jobs` context and the root has
   `PARALLEL_MEASURE_MINIMUM` leaves, the workers allocating nothing and sharing nothing but
   the faces' published tables - which gives its unwrapped width and its floor; every
   `measure_t` leaf is asked for its natural width (main thread).
1. **Fit widths**, reverse walk: a leaf's fit width is its intrinsic width (a plain box: 0);
   a container's is the sum (row) or maximum (column) of its flow children's widths plus gaps
   and padding - fixed children count as their extent, fit ones as what they came to, grow and
   percent ones as their minimum. Absolute children and floating roots contribute nothing. A
   wrapping row's floor is its widest child, since it can break.
2. **Grow and shrink widths**, forward walk. In a row the free width after fixed and fit
   children is shared by grow weight; a child that hits its maximum drops out and the
   remainder is redistributed (bounded by the child count). When the children overflow, fit
   children shrink toward their floor in proportion to their slack; fixed ones never move, so
   overflow is then real and `overflow` decides what happens. In a column every grow child
   takes the content width, `stretch` gives a fit child the same, percent resolves. A
   **collapsing** container (`collapse`) first hides the flow children that do not fit, lowest
   `priority` first and the last declared first among equals, never a `never_collapse` child;
   hidden subtrees take no room, get empty rectangles and are readable as `hidden` next frame. A
   collapsing child that **folds with its parent** (`collapse_with_parent`) is no
   candidate itself: its own flow children are, in the same one order, standing where it stands,
   and it counts as what it holds - its padding, its visible children, its gaps - as they go. One
   level only: a pooled child's own pooled children fold in that child's pass, never its parent's. A
   field with nothing to fold with (the box or its parent not collapsing, or the box out of the
   flow) is `collapse_with_parent_alone`, and nothing.
3. **Wrap**: a `wrap` row breaks its children into lines against its content width; text
   leaves break their lines (or truncate) against their solved width, `measure_t` leaves are
   asked for their height at it.
4. **Fit heights**, reverse walk, as pass 1 on the other axis, a wrapping row stacking its
   lines.
5. **Grow and shrink heights**, forward walk, as pass 2; in a wrapping row a grow or
   stretched child takes its line's height, and `stretch` across shares the spare height
   among the lines.
6. **Place**, forward walk: positions from padding, gap, alignment and distribution; absolute
   children from their `offset` in the parent's content box; scroll containers subtract their
   offset, clamped to the content extent so a shrinking content never leaves a position
   pointing at nothing; snapping; clip rectangles intersected down the tree (`clip` and
   `scroll*` start one, `visible` inherits the parent's).

A wrapping column breaks against its solved height, after the width passes; its fit width
counts one column, so the extra columns overflow it - a column that wraps wants a definite
width. Scope elements (`push_forced_state`, a part's root) are transparent: their children lay
out as their parent's, and their own rectangle is the union of what they wrap.

**Scroll containers.** `overflow_t::scroll_x` / `scroll_y` / `scroll` need an id: the offset is
store state (the core's own kind, in points, `float64_t`), so a container without one is a
`scroll_without_id` diagnostic and lays out as `clip`. The content extent is the solved
extent of the children. `scrollbars = true` makes `begin_box` declare two track elements as
its first children, absolute over the right and bottom edges of **the container itself** (the
theme's bar width; 12 points until a theme is applied), hidden while the content fits. They sit
outside its padding, where a scrollbar sits in every application: padding says "keep my content
off my edges" and a bar is part of the frame rather than part of what is in it, so a padded page
puts its bar on the window's edge and a full-width scrolling child of it keeps its own bar a
padding's width clear of the parent's. The room is still never taken out of the content - a
container that wants its content clear of the bar gives itself that much padding. The thumbs are
drawn at emission and hit by the core (the render and interaction stages), so a track needs
no size at declaration. Every scroll area pyco base draws is this; there is no second scroll
implementation.

**What a press on a track beside the thumb does is a person's setting**:
`ui::set_scrollbar_press(context, press)`, and `scrollbar_press(context)` to ask. `page`, the
default, moves the content a viewport toward the press, once. `jump` puts the middle of the thumb
under the pointer - the content at that fraction of its extent, which is the place a mark drawn on
the track stands for, so a press on a code editor's change, diagnostic or find mark goes to it - and
the press then **holds the thumb**: the hand goes on dragging from there without a release, and
`scroll_dragging` answers it as it answers any held thumb. Within half a thumb of either end the
middle cannot reach the pointer, so the thumb stops at the end and is held where the pointer is in
it; held by a middle the pointer is not on, it would stand still for half its length before it
followed the hand back. A press on the thumb picks it up either way. It is on the context and not in
the theme for the motion scale's reason - the setting an OS asks as "click in the scroll bar to" is
no preset's character, and `set_theme` would undo it - and a share group's contexts have one between
them. It is read by the press, so one already held stays what it began as.

**Virtual containers.** For content that cannot be declared whole - a sheet, a code editor's
lines, a log - whose extent on screen must be known before it can be declared. `virtual_box`
declares the container as a leaf with `virtual_t` (the whole content's extent in `float64_t`
points, a `declare` callback); once its rectangle is known the solver hands the callback a
`viewport_t` (offset and size in points, the scale) and the callback declares the visible rows
and cells as ordinary elements - absolute children positioned relative to the viewport's
origin, with offsets the caller computes in `float64_t` - which form a nested root solved right
after it returns, so a row a billion points down lands on its exact pixel. Inside `declare`
everything a component may do is allowed; ids derive from the container's, the scope is the
container's. The container is a scroll container on both axes whose extent is the whole
content; frozen panes are sibling virtual containers sharing one offset through the caller's
state. `virtual_item(frame, box, item_options, content)` is the same container declared as an
**item**: the keyboard, the OS text input session and the pointer belong to the container while
its rows are declared inside the solve, and its pointer arrives in the *viewport's* space rather
than the content's - which is what the code editor's view is, and what an item declared inside
the callback could not be (it would be one row's rectangle, in the content's coordinates, with
its chords routed to whichever row happened to lie under the pointer).

**What scrolls inside one**: the container's own content is declared against its
viewport, so it is placed unscrolled and its scroll result is the pass it stands in - the frame's,
or the outer container's where it is nested. Everything else in the content is placed as it is
anywhere: a scroll container declared in it (a code block in a rendered view) scrolls, shows its
thumbs and is told its result; and a virtual container nested in another's content has its result
there - its virtual extent against its room - so it has its thumbs and the wheel scrolls it.

**A place asked inside `declare`**: `set_scroll_offset` on the container from its own callback is placed
from the **next** frame, judged against that frame's extent - this frame's content is already declared against the
viewport it was handed. So a view that learns its extent while declaring (prose wrapped at the width it is handed)
asks its place there and declares the extent that holds it next frame, and the ask stands: the solve clamps a
container's offset once a frame, in the pass the container stands in, never again in its own content's pass. Past
the next frame's extent it is clamped then and written back, as any offset is. Until that solve, `scroll_offset`
answers the place asked. A wheel or a thumb in between moves from the place the person saw, as always.

**Custom measurement** (`measure_t`), the extension seam: a node graph's node body, an app's
plot. Asked for its natural width first (`axis_t::x`) and its height at the solved width
(`axis_t::y`), on the main thread, pure over its `user_data`, answering in pixels (the request
carries the scale). A measured leaf shrinks to its extent's minimum; a leaf that must not
shrink says so with `fit(minimum)`.

**Text leaves** (`text(builder, "label", text_options_t)`, `docs/text.md` for the module
underneath) are the solver's own leaf kind. At declaration the leaf captures the face, size
and paint it inherits from the scope (`style_t::face`, `font_size`, `text` on any ancestor
box; the options' `style` overrides them for this leaf; the context's `description_t::font`
and the theme's `font_size` are the defaults - 15 points of Inter, the em) and copies the
string; the measure pass shapes it, the height pass wraps or truncates it against the width
the solve produced, and emission draws it as glyph records. Its fit width is the unwrapped
text - the widest of the lines its hard breaks make of it, a label of two lines being as wide
as its wider one; `wrap` (`word`, `character`, `word_then_character`) lets the leaf shrink to
its widest unbreakable piece - a word's under `word`, a grapheme's under the two that break
inside a word - wherever the room is narrower than the text: a `grow()`,
`percent()` or `fixed()` width, or a fit one held to its row or its column;
`truncate` (`end`, `middle`) puts an ellipsis where the width runs out and lets the leaf shrink
to nothing; a leaf that does neither keeps its width. Under `word` a token wider than the room
overflows it - a path breaks only at its spaces and hyphens, `/` being no break - and
`word_then_character` breaks inside it there. **The solved width is a
bound, and it may be nothing**: a leaf squeezed to exactly no room draws nothing - it never
draws outside the box it was given, and under its mark's own width not even the mark - and a
wrapping one there is as tall as at one pixel, a word a line (the solver says
`text::layout_options_t::constrained`; a bare 0 is the text module's "no width at all", and
read as that the label was drawn whole across its neighbours). `maximum_lines` holds a
wrapping leaf to that many lines, the last of them cut by `truncate` where the text runs on
(`text::layout_options_t::maximum_lines`, `docs/text.md`): a name in two lines and an ellipsis
is `{.wrap = word_then_character, .truncate = end, .maximum_lines = 2}`, and the element is
two lines tall at most. The line at the limit carries the mark whenever text follows it, a
hard break included, and **a leaf's fit is what it draws**: held to fewer lines than its hard
breaks make of it, a leaf with no width of its own is as wide as the lines it keeps - the mark
on the last of them with them - and nothing of the lines it drops. `line_height` stands each line in a box that
multiple of the leaf's size (`text::layout_options_t::line_height`, `docs/text.md`): the leaf's fit height is its lines'
boxes, its letters centred in each; a lit run's ground and a decoration stay with the letters. `align` places each line inside a wider element; `padding`, `id` and
`key` are the box's. A newline in the string is a hard break.

**Transform roots.** `box_t::transform` (copied at declaration) makes a box a transform root:
its own rectangle is in its parent's space, its children are laid out in its local space - the
content box divided by the transform's scale - and their rectangles are written in local
units, unsnapped, with the clip chain restarted there; the renderer and the hit test apply the
transform (their stages). Its **padding is in those local units as well**: a child is placed at
`padding / scale` from the root's own corner, which is 0 there rather than the solved position.
A pan-zoom canvas is one box, and so is any layer for the length of its entrance - which is what
made a padding of 0 there visible after years of nothing declaring a padded one.

**A zoom: a subtree at its own scale** (`box_t::zoom`). A transform root
**magnifies** what was laid out: its children are solved once at the window's scale, and the
renderer scales the pictures - text rasterised at 14 pixels and drawn three times as big is a
blur, a hairline is three pixels, a corner's radius grows with it. A zoom **re-solves**: the box and
everything in it is solved, recorded, drawn and its text shaped at the context's scale times its
zoom, so a node at 300 % has text rasterised at three times the size, hairlines one pixel and every
edge on the pixel grid. The two answer different questions and both stay: a zoom is what a diagram's
nodes, a document's page or a preview at another size want, and a transform root is what a layer's
entrance, a turned card and anything that must not lay its text out again every frame want.

As CSS's `zoom`, the box's own numbers are at its zoom too - its extents, padding, gap, `offset`,
style lengths and its own buffer - so a zoom box is exactly the root of a context at that scale, and
draws what such a root draws, moved to where it stands. Each element carries one scale, the
context's times the zoom of its scope (`scope_t::zoom`, the product of every zoom above, outer
first): the solve turns a length into pixels by the scale of the element whose box it is read from -
a child's extent at the child's, a parent's padding and gap at the parent's - the recording by the
element's, the emission by the element's. `scale(builder)` is the context's scale times the open
scope's zoom, which is what every component lays its text out at. 0 is no zoom; a negative, an
infinite or a NaN one is an `invalid_zoom` diagnostic and read as 1. A box whose zoom is not 1 is a
new pixel grid, as a window is: its corner is snapped to a whole pixel, and **everything in it is
placed and snapped in its own grid and then moved by the grid's origin in whole pixels** - so a
whole-pixel move of anything above it, a box moved or a container scrolled, moves everything in it by
those pixels, to the bit, every edge on an exact half decided as at the window's corner. Summed onto
where the box stands, a float32 near a half rounds by the box's magnitude, and a node's edge was a
pixel one way or the other by where the view stood. **The grid's origin is where the box is seen**:
its corner where the corner stands inside its clip, and its clip's edge rounded to a whole pixel
where it does not, per axis - so its arithmetic is at the window's magnitude however far off its
corner stands: a diagram's content stands a million pixels above its canvas, and its nodes are placed
from the canvas's edge. Not promised: a clip's edge or a move of a fraction of a pixel, and a box
whose corner stands outside its clip moving under a fixed clip, where the positions in it step by
whole pixels at the window's magnitude as any element's do. None of it at a zoom of 1, which is the
code with no zoom in it, nor inside a transform root, which has no pixel grid. **A layer is the window's**: a floating root, an overlay, the core's drag image and the
inspector opened inside a zoom begin again at the context's scale, and a layer's root that says a
zoom of its own is at that zoom.

What is drawn is right at any zoom, and so is what is read back. **A number handed across
a zoom is in the points of the scope it is asked or handed in, measured from the window's origin** -
the window's pixels over that scope's scale. So `pointer(builder)` and `drag_place(builder).point`
answer the open scope's points, and `(pointer - rectangle) / scale` comes out in a component's own
points with nothing new in it, the two being divided by one scale. An item's `pointer` and
`rectangle` and `element_result` stay pixels, and each says the scale it was solved at
(`item_t::scale`, `element_result_t::scale`): last frame's pixels are turned into points by that and
never by `scale(builder)`, which is this frame's and another number in the frame a zoom moves - a
chart, a table or a slider read back through it would flash by the zoom's change. `item_t::wheel_points`
is the item's own points.

**A frame that met a refusal derives nothing that outlives it**. A text the solver or a component was
refused room for is not drawn that frame, and the elements round it may solve short. So `element_result_t::refused`
says the frame its pixels were solved in met one - a text context's door refused (layout, measure, a fit, from any
thread), or the ui's own room for a text's glyphs, its lines or the measure's list - and every write-back of solved
geometry into lasting state skips such a frame: the scroll clamp's put-back, the diagram's node sizes, a pane's size
and its drag anchor, a popup's and a tree's reveal. The frame draws by what it solved, and the next one, refused
nothing, decides. A person's gesture mapped through last frame's rectangles is left as the person's: dropping it would
lose a press or a drag, and the next frame corrects the map.

**And a refused frame releases nothing it did not declare.** A component a room was refused may be kept from
declaring part of its tree - the code view's rows when its frame's scratch is refused, its sections, a list - and the
store's sweep at `end` would release every `while_declared` entry under what went undeclared, losing for good the
state of the fields in a section for one refused frame. So a component says it with `mark_refused(builder)`, after
`set_error`, and a refused frame - by its texts or by that word - sweeps no such entry; the next frame refused nothing
releases what is still not declared. The code view keeps its frame's record in a block of its own, had with its state
(which holds only the pointer: a value in the store that moved every frame would ask a frame every frame), and its
options' arrays in lists of its state reused frame to frame - so at rest nothing it needs after its call returns is
allocated at all.

**The abandoned frame**. A refusal of the frame's own room - a record of the tree (an element, a box, a
scope, an id, an open container), the input's resolve, a layer, a primitive or a run of the recorders, a part's
sentinels - leaves no tree that can be solved: indices half made cannot be made right. So the frame is abandoned, from
`begin`'s call to `end`'s:
- it is said once through `set_error` ("the room for ... was refused: the frame is abandoned, and the last one
  stands"), and a frame is asked for at once (the inspector's "why this frame" says "an abandoned frame");
- **the last whole frame stands**: its tree is what the next frame's input resolves against, and its buffer is what
  is drawn. A frame is built in the arena the last whole frame is not in, so any number of abandoned frames in a row
  keep it;
- declarations after the refusal answer nothing - an element 0, `begin_floating` false, an item `{}` but for what it
  answers from the resolve (a click resolved this frame reaches the app here, and not again), `last` and `current`
  0 - and **with the ids they would have had**: a chain of seeds `ABANDONED_DEPTH` deep stands in for the open
  containers, so `id`, `write_state` and `release_state` land where a whole frame's would. Past that depth `id`
  answers 0;
- `end` applies the store's operations, the frame's and each part's, and **sweeps nothing**: nothing undeclared is
  released, no entry changes hands. The focus requests, the layers' opens and closes and a drag cancel land as ever;
  the drag's pick-up and the text session wait for a whole frame;
- a part whose own room is refused is abandoned on its own builder and abandons its frame at the splice, its store's
  operations kept as every part's are; and so does a part whose place in its frame is refused, since the splice has
  every room it writes before its first;
- **`end`'s own rooms are the same**: the walks, the solve (its walk, records, a wrapping container's
  lines, a scroll container's record, a virtual container's and an anchored box's walk, a floating root's walk and
  arrow), the placed calls, the layer order and the emission (its records, clips, transforms, gradients, rings, thumbs,
  the main thread's temporary memory for a text's quads, a path or a mask) are each had before they are written, and
  `end` asks the latch at each phase's boundary - so a frame latched by the drag image's declaration, the inspector's,
  a virtual container's content or a placed call's recorder ends abandoned too, never half drawn. A virtual
  container's content that latches stops the solve there; a placed call that latches is the last that runs. Two
  rooms stay refused, the frame published short: the measuring list and a text leaf's lines;
- **`write_state` answers null when its own room is refused**, said, and abandons the frame (or the part). Never a
  stand-in: the copy it hands back carries the entry's ownership, so a second one would free what the live entry
  still points at. A caller writes nothing then, and **closes whatever it opened before it returns**, or every id
  after it would fold the wrong container's seed; a write refused in a frame already abandoned is lost, and said.

`mark_refused` is the other depth: a refused frame is declared and solved, and only short; an abandoned one has no
tree of its own at all.

**A point a layer stands at** is one of two things. A bare `anchor_point` - no `anchor_id` - is the
caller's points, turned into the window's where it is handed: it lands where it was asked in that
frame and then is the window's, standing where it opened while a zoom around it moves. A point that
rides something names it: `anchor_id` with `at_point` makes `anchor_point` a point in that element's
own points from its top-left, placed by the solve from the element's rectangle and scale of the
same frame, so it rides a zoom, a scroll and a placement exactly. A point kept from window points
cannot ride a zoom: a node standing at `X0` has its content at `X0 + L * s`, whose points from the
window's origin are `X0 / s + L`, and that number moves with `s`. A context menu stands at the press
on the item that was pressed, and the code view's completion, hover and signature at the caret of
the view. A root anchored to an element that is not in the frame, or is collapsed away, is hidden
with everything in it for that frame - never placed from a point that names something absent - and
back on its point in the frame the element is. **`floating_options_t::no_narrower_than_anchor`** holds a root at least as wide as its
anchor along the edge it hangs from, in pixels - a dropdown's, a combo's and a reference picker's
list is as wide as its field on the screen, the layer being the window's.

**The hand's distances are the window's**: the drag threshold, the double click's distance, an
event's deltas, the edge scroll's band, tolerance and reach, and `frame_size(builder)`, the window as
a layer sees it. **The content follows the fingers**: a frame's wheel travel enters a container's
offset times the context's scale over the container's, so a notch is forty-eight of the window's
points at any zoom; a track's page is the viewport in the container's points; an edge scroll's travel
is a speed on the screen. A scroll offset is its container's own points wherever it is asked. An
element's eased placement (`box_t::motion`) is remembered in the nearest zoom root's own points, from
its snapped origin, so a zoom that moves moves nothing inside it; a zoom root's own placement is in
its parent's space. A dockspace inside a zoom is no titlebar.

**A paint says its rule and the emission applies it**: an image paint holds no scale -
a pattern says the points one texel covers (`texel_points`, what `checkerboard_paint` says), a sprite
its sheet's density (`density`) - and the scale it is drawn at is the element's, so a checkerboard,
a sprite and a sheet's named styles are right inside a zoom and across a change of scale alike.

`pyco-ui-tests --zoom` holds every page it can to the rule - wrapped in a zoom at 0.5, 1.5 and 2 at
scales 1 and 2, its band 0 against the page as the root of a context at the product, a page staging
its pointer in the window's points - and each to **a zoom that moves**: the page in its own room at
1.5 for every frame but its last and at 2 in that one, every element and every record of band 0 within a pixel of
the page held at 2 (a stroke's quads as the box round each clip's). **A page leaves a form, not the
property**: it is named out of the form at the origin, the moved one or both, with what fails on it,
and held to the rest. Every run holds every page at an explicit zoom of 1 to its own buffer, byte
for byte.

**Floating roots** (popups, menus, tooltips, opened through the layers)
are separate roots placed after the main solve against an anchor of the *same* frame - an
element's rectangle by id, or a point - by one rule (`placement_t`: a `side_t`, an alignment
along the anchor's edge, a gap): on the chosen side; flipped to the opposite side when it does
not fit there but fits opposite; clamped into the window, since an anchor scrolled off the
display must not take its menu with it; and when it fits on neither side, capped to the
roomier side's extent and solved again against it, so its content scrolls. Along the anchor's
edge a root wider than the window is held to the window's extent and solved again first,
its fit children held to it and its truncating leaves giving way - a menu row's trailing muted text
before its label - so a menu stays inside its window; one that fits solves as before. `start` alignment
flips to `end` when it would run off the window, `center` only clamps. **A negative gap is
overlap**: the root stands over its anchor's edge by that much, and the room, the flip and the
clamp all read it so - flipped, it is over the opposite edge by the same amount.
`{above, end, -8}` is a thing lifted off its anchor, its foot eight points inside the anchor's top
edge at the far side: how a game draws what a hand holds over a slot. A floating root is
never clipped by the anchor's ancestors: a popup opened from a row inside a scroll area
escapes the scroll area. The one-frame placement lag is gone by construction.

**Invariants**, asserted in debug and fuzzed in `pyco-base-tests` (`--seed N` reproduces a
run): no NaN, no negative size; every edge on the pixel grid outside transform roots; the sum
of grow extents equals the free extent when nothing is clamped; a zero-area element is legal
and draws nothing; the solve is deterministic for a given tree and scale.

### Style

The look is three layers and no stack. **Tokens** (`theme_t`, set on the context with
`set_theme`, read with `theme`) are what every component derives its default style from and
what the core draws its own overlays with. **A per-element `style_t`** (`box_t::style`) is
merged over that default at declaration: a set field wins, an unset one falls through, so a
caller says only what differs. **Inheritance** folds the text paint, face and size and the
opacity into the scope as boxes open - `scope(builder)` carries them beside `disabled`, the
forced state and the control size - and the opacity multiplies down the tree. There is no
pass after declaration and nothing for a worker-built part to wait for: a part starts from
the scope its mount point has.

Zero is unset in every field - `paint_kind_t::unset`, `length_t{}`, an invalid face - and a
transparent fill is `none()`, which is set. That is what lets `merge_style` work one branch
per field and lets `style_t{}` mean "the theme's look, inherited". A `paint_t` is solid
(`solid(color)`), a gradient - two colors (`gradient(from, to, start, end)`, the axis in unit
coordinates of the painted box) or a run of stops laid linear, radial or angular over the box
(`gradient(&run, geometry)`, "Gradients" under the authoring controls) - or an image: `image(texture_or_surface, source, tint)` draws
a region of a texture (source pixels; an atlas is the normal case) stretched over the box,
`sliced(..., slices, edge_fit, center_fit)` a nine-slice skin whose corners keep their source
size times the pixel scale while the edges and the centre stretch or tile. **The pixel scale is a
rule the paint says and the emission applies at the scale it draws at**, so one
paint is right in any zoom and across a change of scale: `pixel_scale`, where it is said, is that
many device pixels a source pixel at any scale; else `texel_points`, a pattern's texel in points, is
drawn exactly - that many points times the scale, unrounded; else the paint is pixel art, drawn at
the scale over its `density` - the source's pixels per point, 0 reading as 1 - rounded down to a
whole number and never below 1, so it stays crisp on Retina and a corner is never larger than
proportionate. A paint carries a
`graphics::texture_t` for the gpu backend and a `shapes::surface_t` for the software one; a
skin replaces fill and border together, and slices say how the image is cut, not how content
is laid out. **Image paints merge one level down**: between two image paints a set texture,
source, slices, fit, sampling, tint, pixel scale, density or texel size wins and an unset one
inherits, so a state variant says only what changed - the region, or the tint. **`paint_t::sampling`** says how an image is read:
`automatic` is nearest for a sliced or tiled paint at a whole pixel scale - pixel art - and linear
for anything else; `nearest` asks for the texel under each pixel's centre and brings the pixel-art
edge snap with it, the paint's rectangle put on whole device pixels edge by edge; `linear` forbids
both. **`checkerboard_paint(context, square)`** is the checkerboard a translucent color is read
against - a 2 x 2 texture the context owns, tiled nearest at `square` points a cell (its
`texel_points`) from the painted rectangle's corner, where the cell is dark - and it is one record
over any rectangle. The color
picker, a field's swatch, a gradient's ramp and stops and the canvas all draw this one, in
`CHECKERBOARD_DARK` and `CHECKERBOARD_LIGHT`; under a shape that is not on the device grid a
component clips it to the shape, since a nearest paint's own edges are snapped.

`style_t` is `fill`, `border` + `border_width` (inside the box; a gradient here is a ring of its
own, drawn over the fill, and an image reads as its tint), `corner_radius` (per corner), `shadow` (`shadow_t { blur, offset,
spread, color }`, drawn when the color has alpha) and the inherited `text`, `face`,
`font_size`, `icon_size`, `opacity`. **Named styles**: `set_style(context, name, named_style_t)` keeps a
base style with `hovered`, `active`, `focused` and `disabled` overrides on the context, and
`theme_style(context, name, state)` returns the base with that state's set fields merged over
it - an unknown name is `style_t{}`, so a theme without a skin for something falls through
to the tokens. The theme file's `style <name>` records will fill the same table when the
component port lands. **Images by name** (`register_image(context, name, texture)` and the
surface overload) record what a name in a theme file means, once per texture.

**How big a picture is.** A paint does not say: `source` `{}` means "all of it", and only the
renderer knew how much that was - so a picture put in a box was stretched to the box.
`image_size(context, paint, &size)` answers in source pixels: the region the paint names, else the
whole picture - **the paint's surface where it carries one, on either backend, else its texture**,
which is the renderer's own rule for what `source` is measured in - with a quarter turn
(`rotation`) swapping the two, since it is the picture as drawn. It is false, with `{}`, for a
paint that is no image or names nothing alive on **this context's backend**: no surface with
pixels on the software one, no live texture on the gpu one. With `rectangle_fit(size, inside)` - core's one definition of a size standing in a
rectangle with its aspect kept, centred - it is how a component stands a picture in a square, and
how a box is sized *by* one:

```cpp
vector2_t pictured = {};
ui::image_size(ui::context(frame), thumbnail, &pictured);
ui::add_rect(buffer, rectangle_fit(pictured, {0.0f, 0.0f, 64.0f, 64.0f}), {.fill = thumbnail}); // not squashed into the square
```

A tile's thumbnail, a reference field's plate and the image a drag carries all go through those
two, so a picture that is not square is not squashed in any of them. (A `rectangle_fit` of a size
with no area fills the rectangle: a gradient or a color given as a "picture" has no aspect to
keep.)

### Drawing

Everything visible is a plain buffer of primitives emitted from the solved tree at `end`,
and two renderers consume it. For each element, in walk order: its rect (shadow, fill and
border from its style - one record draws all three; an image fill goes between the shadow and
the border as records of its own, nine for a sliced paint), then its element-local commands,
then its children, then its overlays (the scrollbar thumbs; the focus
ring and drag ghost). Anonymous boxes with `style_t{}` emit nothing; hidden children
(collapsed rows, tracks over content that fits) are skipped with their subtrees. A clip is
pushed for the children of every box whose `overflow` is not `visible`, with the box's corner
radii, so a rounded scroll area clips its content to the rounding; a transform root pushes
its transform. Every record carries its clip, transform and layer. Nested rounded or
transformed clips chain, up to `MAXIMUM_CLIP_CHAIN` (8) deep, while plain rectangles in one
space are intersected instead; clipping is done by signed distance, and none of it breaks a
batch.

**Element-local commands** (`element_render(builder, element)` gives a `render_buffer_t`)
are how a component and an app draw inside an element whose position is not known at
declaration: everything recorded is in points from the element's top-left after the solve,
clipped by the element's clip and given its opacity. What a declaration records needs no
callback, so it works on a worker building a part, and a spliced part's commands come along;
and it moves with the element, drawn at the element's place in the frame it is drawn. What is
the frame before's is a place worked out from *another* element through `element_result`, so a
line drawn at declaration between two elements trails whichever moved - and is drawn instead in
the box's `box_t::placed` call, into the same buffer ("Drawing after placement", below). `overlay_render(builder)`
draws above every layer in window points: drag ghosts, marquees. The recording API is
`add_rect(buffer, rectangle, style)`; `add_stroke(buffer, points, count, stroke_t)` - a
polyline with a width (`{}` = 1 point), cap, join, miter limit, a solid or gradient paint,
optionally closed, tessellated at recording into feathered quads that tile the stroke
exactly (each join's shared inner corner is computed, the join piece reaches it, and only
the stroke's outer edges feather, so no seam shows and a translucent stroke never
double-blends). **Every side two of its pieces share is the same two points, bitwise**: a corner
is computed once, at its vertex, and read by every piece that touches it, and a segment that a
piece meets at the vertex itself - a join too short to share its inner corner, a round cap, a
round join at a reversal - is split along its spine, since a piece meeting a side at a point in
its middle shares no side at all and leaves the pixel centres between the two lines to nobody
(a pinhole on the gpu in a chart's line). A shared round join is one fan from
its inner corner over the arc; a **reversal** - a decimated line's every spike, where the stroke
turns back over itself - is a half turn under a round join and a flat, feathered end under any
other, a miter at a half turn being past every limit. A point with a coordinate that is not finite
is a **gap**, `add_ribbon`'s rule for a pair: the line is stroked as the runs between such points,
each with its own caps (a closed line with a gap is open there), and the paint is laid over the
whole stroke's bounds, so a gradient runs on across the gap. That and the dropping of a repeated
point are what give every segment the tessellator is handed a direction, which it asserts - a NaN
once read as a zero direction, and a zero direction as a reversal at both its ends;
`add_path(buffer, path, paint, rule)` - a `shapes::path_t` rasterised at
the buffer's scale into a coverage mask cached in the text context's atlas by the path's
hash and drawn as one record - or, when the mask is larger than one atlas entry may be (a page
less its padding, 1023 pixels on the default page), cut into tiles that each fit, every tile
rasterised through its own window, cached under its own key and drawn as a record of its own.
The tiles meet on whole pixels, so there is no seam, and the paint is placed against the whole
mask, so a gradient runs on across them; before this a path that size was refused by the atlas
and drew nothing at all. `add_ribbon(buffer, first, second, count, paint)` - the surface between
two polylines of `count` points each, one quad record per piece between neighbouring pairs, with
the sides two pieces share drawn hard and only the outline feathered, so a translucent ribbon is
one fill and not a row of shapes with a hairline between every two. A piece whose two sides cross
is split at the crossing, a piece of no area between two sides that differ (a step's vertical jump)
draws nothing and its neighbours are cut where their sides stop overlapping, a pair with a
coordinate that is not finite is a gap that ends one run and begins the next, and a ribbon whose
last pair repeats its first **exactly** is closed - a copied pair, never a recomputed one, since
`cosf` at 0 and at two pi disagree in the last bits. It is the shape of an area under a line, a range
band, an annulus sector, a pie slice and a histogram's bins, and it never goes near the atlas: that
is `add_path`'s, which caches every shape it is handed and is the wrong tool for one that changes
every frame. `add_text(buffer, paragraph, position, paint, decoration)` - a
`text::paragraph_t` laid out at the builder's scale (`scale(builder)`; its geometry is
pixels, `position` is points) as one glyph record per glyph sharing the paint, plus a
decoration per line (a color glyph - an emoji - drawn from the atlas's color pages in its own colors, at the
paint's opacity and never its color, as browsers draw emoji: a solid paint's alpha, a gradient's none):
`underline` and `strikethrough` at the metrics of the style of the line's
first glyph (its `style_face`, never a fallback's face; an empty line takes the paragraph's own
`face` and `pixel_size`, the style it was laid out under), a `squiggle` stroked under the line, a
`box` around it; `add_text(buffer, paragraph, position, paint,
runs, run_count, decoration)` - the same paragraph in several colors, which is what syntax
coloring, a squiggle under one word and a hovered identifier's underline are: a
`text_run_t { byte_begin, byte_end, paint, decoration, decoration_paint }` gives a byte range
of the paragraph its own paint and its own decoration (drawn on every line the run crosses,
so a wrap splits it into two), an unset paint meaning the base one. The line stays one
paragraph, so the line cache, the tab stops and the kerning across a color boundary are
untouched, and the records are the same records in the same order as the paragraph without
runs. Runs are sorted by `byte_begin` and do not overlap; unsorted or overlapping runs are an
`invalid_text_runs` diagnostic and the paragraph draws in the base paint. **A run's fill**:
`background`, `background_radius` and `background_padding` draw a box behind the run - inline code's - on each line it
is on, before that line's glyphs, rounded at the run's own ends and square where a wrap cut it; its room across is a
`text::span_t` inset over the same bytes, without which a sideways padding overlaps the neighbouring glyphs. `add_icon(buffer, set, index, position, size,
paint)` - a figure from a baked icon set, rasterised at the buffer's scale into the atlas
(keyed by set, index and pixel size) and drawn tinted, which is what `ui::icon` becomes - and
`add_icon(buffer, set, index, box, turn, mirror, paint)`, the same in `box` as drawn: the outline fitted
into the box as unturned (its extents swapped under a quarter or three quarters), mirrored across its
vertical axis, then turned clockwise, before it is rasterised, never the bitmap, and cut into tiles past
one atlas entry as `add_path` is; and
`clip_push(buffer, rectangle, radius)` / `clip_pop`, `transform_push(buffer, transform)` /
`transform_pop` (scale, then rotation, then translation, about the buffer's origin). A push
left open at `end` is an `unbalanced` diagnostic, closed for the caller.

**Drawing after placement** (`box_t::placed`). What a declaration records
into an element's buffer moves with the element; what it works out from *another* element, through
`element_result`, is the frame before's. So a line drawn at declaration between two elements takes
their places from the frame before and trails whichever moved, by a frame each time it moves - a
node opening under `revealed()`, a field growing as it is typed into. A box that asks is called
once its frame is solved, and draws into its own buffer from where its descendants were placed
**in this frame**:

```cpp
static void draw_wire(void *user_data, ui::builder_t builder, ui::element_t element)
{
    const wire_t *wire = (const wire_t *)user_data; // in frame_allocator's memory: it lives until end returns
    ui::element_result_t from = ui::element_result(builder, wire->from); // this frame's, inside the call
    ui::element_result_t to = ui::element_result(builder, wire->to);
    ui::element_result_t canvas = ui::element_result(builder, wire->canvas);
    float32_t scale = ui::scale(builder); // the box's
    vector2_t line[2] = {{(from.rectangle.x - canvas.rectangle.x) / scale, (from.rectangle.y - canvas.rectangle.y) / scale},
                         {(to.rectangle.x - canvas.rectangle.x) / scale, (to.rectangle.y - canvas.rectangle.y) / scale}};
    ui::add_stroke(ui::element_render(builder, element), line, 2, {.paint = ui::solid(color)});
}
ui::begin_box(frame, {.id = "canvas", .width = ui::grow(), .height = ui::grow(), .placed = {draw_wire, wire}});
```

The calls run once a frame, after the whole solve - every floating root and every virtual
container's content placed - and before the frame is emitted, each box that asked in
declaration order, on the main thread inside `end`; a box collapsed away is not called. The box's
scope is open for the call, as a virtual container's `declare` runs in its own, so `id`,
`child_id`, `scale`, `theme`, `face` and `font_size` answer the box's - `scale` its zoomed one, inside
a zoom, the scale its buffer is recorded at. `element_result` answers
**this** frame inside the call and the frame before everywhere else, and an id this frame did not
declare is not present there. What the call draws goes into the box's own buffer, after whatever
its declaration recorded and before its children; what is drawn over the children is a box
declared after them, the tree's own painter's order. **It declares nothing**: a box, an item, a
text, an icon, `open`, `begin_floating`, `begin_overlay`, `begin_subtree`, `splice` and closing a
box (`end_box` and the pops) are refused inside it and said once a frame
(`declared_after_placement`), and what a refused declaration hands back flows on quietly. `open`
is among them because a layer nests under the layers open where it is opened, and the call stands
in none: one opened there would not nest under the layer its box is in. What names its target by
id and lands after the emission is not refused - `close`, `drag_pick_up`, `drag_cancel`,
`write_state`, `request_frame` and `focus` - each as it does from anywhere. A box declared in a
part asks the same and is called at `end` with the frame's builder. It is paint: nothing of it is
the settle's.

**Placing against this frame's rectangles** (`box_t::anchor`) is the placing
twin: an absolute box whose offset a function works out in the solve, from where other elements of
the same frame were placed - a port straddling its node's border level with the row it belongs to,
a marker at a point of a wire between two ports, a callout beside a field that grows as it is typed
into - in the frame they move, never a frame behind.

```cpp
static vector2_t beside_row(void *user_data, ui::builder_t builder, ui::element_t element)
{
    const port_t *port = (const port_t *)user_data; // in frame_allocator's memory: the solve is inside end
    ui::element_result_t parent = ui::element_result(builder, port->parent); // this frame's, inside the call
    ui::element_result_t node = ui::element_result(builder, port->node);
    ui::element_result_t row = ui::element_result(builder, port->row);
    float32_t y = row.rectangle.y + row.rectangle.height * 0.5f;
    y = clamp(y, row.clip.y, row.clip.y + row.clip.height); // a closing body's edge carries it to the header
    return {(node.rectangle.x + node.rectangle.width - parent.rectangle.x) / parent.scale - 4.0f, (y - parent.rectangle.y) / parent.scale - 4.0f};
}
ui::box(frame, {.id = "port", .position = ui::position_t::absolute, .width = ui::fixed(8.0f), .height = ui::fixed(8.0f), .anchor = {beside_row, port}});
```

The function answers **the box's offset in its parent's points**, what `offset` would have said had
the place been known at declaration. It is called once a frame, after the root the box stands in
has been placed - the root's own pass and every virtual container's content in it - and before that
root's floating roots and overlays; anchored boxes in declaration order, each placed with its whole
subtree before the next is called, so one called later reads it placed. Its size is solved as
always. Inside the call `element_result` answers **this frame** for what of the same root is placed;
an anchored box declared after it, an element of another root and a hidden one are not present -
a place the frame has not finished deciding is no answer. Rectangles are pixels: a function turns
one into its parent's points by the element's own `scale`. It reads and declares nothing - the
refusals of a `placed` call, said once a frame. To the rest of the frame it is an absolute element
where it was placed - its clip its parent's, so a child of a canvas's content straddles a node's
border uncut; hit, hovered and dropped on there - but for two things: it counts in no container's
content extent, being placed after the extents are known, and `motion` on it is said and is nothing,
its place being the function's every frame. An anchor on a box in a flow is said
(`anchor_not_absolute`) and is nothing; an answer that is no number stands the box at its declared
`offset` and is said (`invalid_anchor`). The settle reads where it stands, as of any element; the
function and its `user_data` are pointers and no term of it.

**Layers and bands.** The frame's tree is layer 0, each floating root takes the next layer
in declaration order, and the overlay buffer comes last. Layers group into bands with fixed
bits - `BAND_FRAME`, `BAND_FLOATING`, `BAND_OVERLAY`, `BAND_INSPECTOR` - so an app can draw
between them without knowing how many popups are open (`draw_options_t::bands`): a 3D
viewport inside a panel is drawn before the UI into the rectangle the panel had last frame,
and the panel's content box has no fill there.

**The gpu renderer** draws the buffer into whatever pass the caller has open, on any
commands, as instanced signed-distance quads: one record per instance (`@record_index`),
one draw per texture change - the atlas is one texture, so a frame of pure UI is typically
one draw per band. The records live in storage buffers of at most `RECORD_INDEX_CAPACITY`
records each, the clip, transform and gradient tables in three more, each written every frame
with exactly the bytes the frame holds and cycled (`graphics::_update_contents`), so
the update never stalls under a frame still in flight; the atlas pages are mirrored into textures
of the ui context and re-uploaded when their version moves. One pipeline per pass shape -
color format, sample count, depth format, depth test - is cached on the context. The shader
is `pyco_base/src/ui/shaders/ui.psl`, compiled by the manual `pyco-ui-shader` target into
the committed `ui_shader.h`, since pyco base cannot run `pyco-shaderc` while building
itself. A quad's **hard** edges - the sides a stroke's pieces, a fan's triangles and a ribbon's
pieces share - are decided **watertight**: in window space, at the exact pixel centre the
rasteriser hands the fragment, from the edge's two ends taken in one canonical order, so the two
quads either side of a shared edge compute the same number to the bit with opposite signs and a
pixel on it is covered exactly once. A tie - a pixel on the line, within a few units in the last
place, since the shaders are built with fast math and `a * b - c * d` fuses - goes to the side
the canonical direction leaves on its left, which is the rasteriser's own rule and is what covers a
fan's centre exactly once when every one of its sides passes through it. Measured against each
quad's own interpolated `local`, as it first was, `pyco-ui-tests`' ribbons page reads 176 wrong
pixels inside an opaque ring of 512 segments and 2 940 inside a translucent band of 300 pieces.
A quad's **winding** - which side of each edge is inside - is its signed area measured from its
first corner rather than from the origin: from the origin the shoelace adds four products the size
of the coordinates squared to get a number the size of the quad, and a thin piece a thousand
pixels out - a stroke's miter at a gentle turn - came out wound at random, every side decided the
wrong way round, and covered stray pixels beside the line (the specks along the charts' violin).
`pyco-ui-tests`' **strokes page** reads both rules back per pixel at scales 1 and 2: every pixel
well inside a stroke one color, and every pixel near one covered as its outline covers it.
Output is premultiplied and blended (one, one minus source alpha); colors are the
theme's sRGB-encoded 8-bit values written as they are, decoded to linear when the target's
format is linear (an `_srgb` or a float format), so the picture is the same on `sdr` and
`sdr_linear`. graphics forbids uploads inside a pass, so drawing is two calls:
`upload(context, commands)` outside a pass (main thread: it records into the context's
buffers, after submitting this thread's pending implicit uploads so a texture made with data
is on the GPU before the draw that samples it), then `draw(context, commands, options)`
inside the caller's pass, on the same commands or on commands submitted after them.
`render(context, frame)` is what a tool calls: upload, a load pass over the frame's current
window's backbuffer, draw, all bands. `upload` / `draw` are for a game drawing its HUD
inside its own pass - with MSAA, in its own color space, in world space through
`draw_options_t::transform`, against its depth with `depth_test` - and for an app drawing
between bands; `primitive_limit` draws the first N records of the buffer. The inspector's step
slider has a limit of its own, the first N of the app's records - the inspector's own are drawn
whatever it says - turned into a place in the buffer by one function both renderers ask:
the overlay buffers are emitted after the inspector's roots, so N of the buffer is not N of the app's.

**Shading only what shows**. Each record is drawn as a quad, its **cover**: the vertex
stage's rectangle grown by the margin the kind needs (a pixel; a shadow's reach; a feather), and
its one duty is that the record's color is zero outside it. `upload` weighs every record before it
stages it (`_gpu_weigh`, whose `_gpu_cover` is the vertex stage's twin) and gives it a verdict,
whose bits go into the staged copy's `header[1]` above the clip's index - never into the frame's
own records, which the software renderer and the inspector read. A verdict changes what is drawn
only under a **pixel-exact** draw - one sample, the default projection, the viewport over the
whole target (`settings.y`), which `render` always is - and any other draw (a `transform`, a
multisample pass, a viewport of the application's) is drawn exactly as before. A record is
**tight** when its transform is the identity, its rectangle whole pixels, and it is a glyph, a
mask, a color glyph, an image or a rect without a shadow: it shows only at pixel centres inside its
rectangle, so its cover is that rectangle, and it is shaded at the pixel's exact centre rather than
at the interpolated point - a texel's or a tile's edge on a centre is then decided as the software
renderer decides it. Under a pixel-exact draw every clip is measured at the pixel's exact centre
too. A record's clip chain is decided once, on the cpu, against the same eight clips the shader
walks: **dropped** when for some clip all four corners of its wide cover lie beyond one side by
half a pixel and a sixteenth - nothing of it can show, under any draw, and it is not uploaded
(`frame_statistics_t::culled`) - and **contained** when every clip holds it, a tight record
inside an aligned clip by its whole pixels or any record by a rounded-box distance of half a pixel
and a sixteenth inside: under a pixel-exact draw its fragments then skip the chain, whose factor
is exactly 1 wherever it shows. The draw runs are planned over the records uploaded, each keeping
its index in the frame, so `primitive_limit` still draws the first N records of the frame. The
slack of a sixteenth grows with the numbers a record and its clip are met at - about 32 ulps of
the largest - so a record near a clip's side a million pixels out is kept and walks its chain.
Under a pixel-exact draw a **quad record** - a stroke's piece, a fan's triangle, a ribbon's piece
- is covered by its own shape, each side pushed out by a quarter of a pixel (a feathered side by
half the feather more): a pixel measured by the record's transform's smallest stretch, so it is a
quarter on screen in every direction. A side of no length but a triangle's, a corner that turns
by less than three degrees, and a corner outside the box cover keep the box cover.
The fragment stage ends two things early: a rect's shadow is not evaluated where its fill is
opaque and covers the pixel whole - drawn over it at an alpha of exactly 1, the fill is the
answer whatever the shadow was - and an image takes the one sample its record asks for, nearest
or bilinear, not both.

**The software renderer** rasterises the same buffer through `shapes` into a
`shapes::surface_t` (shapes.md, "Surfaces"): rectangles with radii as paths (exact
coverage), borders as rings, shadows by the analytic rounded-box formula the shader
evaluates too, gradients per pixel, images by `blit` (a tiled fit repeats the region; nine
slices arrive as nine records, as on the gpu), glyphs and masks from the atlas's CPU pages,
every clip in the chain by signed distance, transforms by transforming the paths and
inverse-mapping the samples; a stroke's quads are filled as one path under `nonzero`, so
its pieces union exactly where the gpu blends them one by one. `present(context, clear)`
clears, rasterises and puts the surface on the window itself: SDL hands over the window
framebuffer where the platform keeps one (Windows GDI, X11, Wayland), and on Apple, which
keeps none, the image is blitted onto a Metal layer of the window's own - one drawable per
frame, which is also where the vertical sync comes from. No `SDL_Renderer` is involved; SDL
is built without one. Without a window `present` only rasterises, and
`screenshot(context, path)` saves what the next `present` produces. **For a window nobody can
see** - on show, and minimized or occluded - `present` rasterises nothing and presents nothing,
but in the frame a screenshot was asked of (`docs/application.md`, Pacing). The two renderers are not pixel-identical - each
keeps its own golden image in `pyco-ui-tests` - but they agree within a few values
everywhere on the render page.

A context is one of the two: `description_t::backend` - `gpu` needs `graphics` and, when
there is a window, the window claimed by it; `software` needs a window nobody else presents
to, or none at all - and `automatic` picks gpu when a graphics context was given. With a
window the frame's root is the window's pixels over the scale (the window's dpi scale unless
`scale` says otherwise), so the frame's pixel size is the window's by construction. The text
context (`description_t::text`, or a private one; `text_context(context)` hands it out for
`text::builtin_face` and `text::layout`) holds the faces and the atlas the glyphs, path masks
and icons live in. `begin` holds a text frame on it - the atlas entries the buffer points at
stay put - that `upload` or `present` gives back once the pages are consumed, and calls
`text::compact` before taking it, so the atlas evicts and repacks only between the draws of
every window that shares it.

### Interaction

Input is resolved by `begin`, once, against the *previous* frame's solved tree: the hot
element by geometry, the active item, focus changes, gestures, key routing, layer dismissals.
The results go into a per-frame table the declaration reads through `item`, so a component
never asks the OS anything and never writes context state - `focus`, `open` and `close` are
requests applied at `end`, like state writes. The events come from `application`'s own
translation (the core hooks the loop's iteration and takes its events for its window), and a test
hands the same `event_t` records to the queue directly, so a whole gesture is driven
headlessly through the path a real window uses. The queue holds
`ui::MAXIMUM_EVENTS_QUEUED` events between frames; if frames stop coming for long enough to
fill it the loss is reported and the next resolve cancels the gesture in flight, because a
release lost in the overflow would otherwise leave a button held for ever.

**Items.** `item(frame, box, options)` declares an interactive leaf and `begin_item` an
interactive container (closed by `end_box`); both return an `item_t` with everything the
resolve decided for that id: `hovered`, `pressed` / `held` / `released`, `clicked` and
`double_clicked` (the second click within `ui::DOUBLE_CLICK_INTERVAL` and
`DOUBLE_CLICK_DISTANCE`), `click_count` (the run those two flags count: 1, 2, 3 ... while each
press follows the last inside the interval and the distance - counted press to press, as every
platform counts it, and reported on the press as well as on the release, so a code editor's
second press takes the word before the button is let go and its triple click can select a line -
`double_clicked` is the release's `click_count == 2`), `right_clicked` / `middle_clicked`, `focused` / `focus_gained` /
`focus_lost` / `show_focus`, `activated` (clicked, or Enter / Space while focused unless
`no_activation_keys` - the press only, never the key repeat behind a held finger), the drag
fields, `drag_over` / `dropped` / `drop` on a drop target, `drop_operation` on a payload drag's
source and `drag_hovered` / `drag_hover_time` on an item a drag is held over (**Drag and drop**,
below), `pointer` in the item's own space, `wheel` and `wheel_points` (the same frame's wheel as
the OS's deltas, which a zoom reads, and as a distance in points, which a scroll does), `pinch_scale` /
`pinching`, `hover_time`, `typed` and `editing` on a
text-taking item, the chords routed to it (`keys`; `key(item, chord)` and
`key_repeat(item, chord)` scan them), `state` (the resolved `control_state_t`: the scope's
forced state, else disabled > active > hovered > focused > normal) and last frame's
`rectangle`. `item_options_t` says what the item takes: `focusable`, `tab_stop` (implies
focusable), `buttons` (`POINTER_BUTTON_*`, left by default), `drag` with `drag_threshold`
and `drag_buttons` (which of the buttons it takes may drag it - the left alone by default, so an
item that takes the right for its menu is never dragged by a right press that wanders, and its
menu opens; a button it drags by and does not take is a `drag_button_not_taken`),
`enclosed_buttons` (the buttons it takes for a press on an item inside it that does not take
them: a press goes to the innermost item and stops where that one does not take its button, so a
canvas that pans by the middle says the middle here to pan over a slider standing on it - opt-in,
and a press on an item that takes the button stays that item's), `hover_only` (hovered and hot as
any item - its tooltip's dwell, its cursor, `hovered` round it - and **for a press as if it were not hit**: a press
of any button, and its release, is resolved from the nearest enabled item round it that is not hover-only, as a
press on that item's own ground, and is nobody's where there is none; a status dot with a tooltip inside a
clickable row, whose click is the row's. What only a press or the keyboard reaches - `focusable`, `tab_stop`,
`buttons`, `drag_buttons`, `enclosed_buttons`, `drag`, `drag_source`, `drag_target`, `repeat`,
`relative_pointer`, `keys`, `focus_keys`, `text_input`, `type_ahead`, `pad_buttons` - does nothing on it and is named once,
`hover_only_takes_input`: its own `enclosed_buttons` take nothing, a focused item's chords and pad buttons pass over
it on their way out to its ancestors, and `drag_pick_up` picks nothing up from it; a `drop_target`, the wheel, a pinch, `hot_keys` and its hit shape still work, as they
walk from the point or from hot), `drag_source`, `drop_target`, `drag_hover` and `no_drop_highlight`, `repeat`, `wheel`, `pinch`,
`text_input`, `keys`, `focus_keys` and `hot_keys` (chords, copied at
declaration), `drag_target`, `cursor`, `relative_pointer`, `no_focus_ring`, `no_blur`, a `role`
and a `label` for accessibility. An item needs an id (`anonymous_item` is the diagnostic).
`interaction(frame, element)` reads a declared item's results again; `element_result(frame,
id)` is what the solve made of any element last frame (its rectangle, clip, `hidden`,
`present`, a scroll container's `content_extent`); `dragging(frame)` is the id being dragged.

**The one-frame rule.** An item's options are read by the resolve from the frame *before* the
input, and its results describe the input resolved at this frame's `begin`. So the frame that
first declares an item's `drag` is one frame too early for the press that starts it, and a focus
request lands next frame. This is the same rule that makes input
consistent for every element - nothing is resolved against a tree that is still being built.

**A component that reads the clock asks for its frame.** The rule's other half, under a loop at
rest (`application::pacing_t::on_demand`): a frame is drawn only where something asked for it.
Input asks by arriving, and the core asks for the frames that follow it until what the next one
would read stops changing; what moves with no event - a blink, a dwell, a value the clock moves, a
read-out polled from somewhere - asks through `ui::request_frame` or `request_frame_at`, from the
frame that draws it, for as long as it wants to be drawn again (**When a context next needs a
frame**, below). A clock that asks nothing works under a loop that draws every frame and stands
still under one at rest, with nothing on the screen saying why.

**Hit testing.** Over the previous frame's tree, layers from the top down: overlays and
tooltips are never hit, a modal stops the walk (nothing beneath it is reachable, inside its
rectangle or not), a layer whose own rectangle covers the point swallows what is beneath.
Within a layer the interactive element hit is the **last declared** whose rectangle,
intersected with its clip and inverse-transformed at every transform root, contains the
pointer: later siblings sit over earlier ones and children over parents, the painter's order.
Two overlapping items are therefore both usable and the one drawn on top wins - the rule
imgui could not give. A disabled item (the scope's `disabled`) is neither hit nor focusable.

**Hot, active, capture, focus.** *Hot* is the element under the pointer - **except while a
gesture is in flight, when it is the item holding the pointer or nothing at all.** Nothing else
may light up under a drag: a dock tab pulled across a toolbar must not hover every button it
crosses, and a divider dragged over a table must not hover its rows. That costs nothing that
matters, because everything which must still work through a gesture asks the *hit* rather than
`hovered` - a drop target's `drag_over` and `dropped` (which is how one lights up), the release
that decides a click, the wheel, and the scrollbar tracks. The cursor follows from the other end:
it is the active item's for the whole gesture, so a divider dragged over a text field keeps its
resize arrow. *Active* is the item pressed with a button it accepts, from the press until
that button's release wherever the pointer goes - and `button` says which on every frame of
that, the frame that reports the release included (a press that became a drag ends with no
`clicked` of any button, so nothing else can), and 0 on every other; `clicked` needs the
release over the same item; a press is a click until it travels the threshold. *Capture*: a `drag` item receives
motion past the threshold until the release, outside the window too - SDL holds the pointer for
as long as a button is down (`SDL_HINT_MOUSE_AUTO_CAPTURE`), so the core asks for no capture of
its own; with `relative_pointer` the pointer is hidden, the OS's relative deltas are reported and
the pointer is put back where the press was. *Focus* is the keyboard's owner, one element id, separate from active: a text
field keeps it while the pointer does anything anywhere. It moves by a press on a focusable
item, Tab and Shift+Tab through the tab stops of the innermost focus scope in declaration
order and around, spatial navigation, `focus(frame, id)`, and a layer that takes it; a press
on nothing focusable blurs unless `description_t::no_blur_on_click_outside`, the item says
`no_blur`, or the press landed **inside a floating layer** - a layer's own rules say what
happens to the keyboard, and a layer that took none must not take one away either, so a press
on a popup's body or on a button in it leaves focus exactly where it was. A focused element that stops being declared loses
focus. `show_focus` is true when focus arrived by keyboard or `focus()` and false after a
click: the ring is for keyboard users, which is why every preset can ship a real
`focus_ring_width` - a mouse user never sees one.

**Focus scopes** are every root - the frame's, each layer's, so a modal traps Tab inside
itself - and any box with `focus_scope`. Tab walks the innermost scope containing the focused
item; with nothing focused it starts in the innermost layer that owns the keyboard, else the
frame. An item that is `focusable` without being a `tab_stop` still has a place in that order:
Tab carries on from where it sits rather than jumping back to the top of the scope.

**Keys.** A chord is a key plus its modifiers exactly (`MODIFIER_ANY` matches any). Chords
are declared by items and consumed innermost-first: the focused item's own, then its
implicit Enter / Space activation, then each ancestor's outward - which is why a combo's
list inside a dialog takes Escape before the dialog does - then the hot item's `hot_keys`,
then Escape closes the innermost layer that closes on it, then Tab moves focus, then the
arrows navigate spatially when the context asks. With nothing focused the chords are offered
to the outermost items of the innermost layer that owns the keyboard, else of the frame:
where an app declares its global accelerators (a `begin_item` around everything). A
declaration can be conditional - a field declares Escape only while it has something to
revert - so Escape falls through when there is nothing to do. `wants_keyboard` is true when a
chord was consumed or the focused item takes typing; `wants_mouse` when the pointer is over
something the ui takes, a press is held, or a modal blocks the frame.

- **`keys` are also a top item's and an ancestor's; `focus_keys` never are.** An item's `focus_keys` are routed to
  it only while it holds the keyboard itself: never as an ancestor of the focused item, and never as a top item while
  nothing is focused. They are a control's own working keys - a field's editing, a slider's arrows, a list's walk -
  which, declared in `keys`, would take Backspace, the arrows or Cmd+Z from an app's accelerators and from spatial
  navigation whenever the control stood at the top with nothing focused.
- **`focus_keys` are declared every frame**, whether or not the item has the keyboard now. A frame's chords are
  routed by the frame before's declarations, and a focus asked in a frame - `focus`, `auto_focus`, a layer that takes
  the keyboard - lands at its end. So a control that declared its keys only while focused had none declared in the
  frame its keyboard arrived in, and every chord pressed in that frame walked past it. A press and Tab move the focus
  inside the frame's resolve, so the frame they land in already knew.
- Every component of pyco base declares its working keys this way: the text fields and areas and everything built on
  them, the code view, dates, sliders, the tree, tiles, the table, the grid, gradients, curves and the game slider.

**Text.** A focused `text_input` item has an OS text input session (`application::
start_text_input` with the item's rectangle as the IME area, moved as it moves, stopped when
focus leaves): the characters typed arrive as `typed` - what a segment field or a type-ahead
reads under any keyboard layout - and an IME's preedit as `editing` with `editing_start` /
`editing_length`. The editor will take both instead.

**Gestures.** Click and double click, drag with threshold (`ui::DRAG_THRESHOLD` or the
item's - the distance the pointer has travelled since the press, so a diagonal drag does not
start sooner than a straight one), wheel with precise deltas routed to the innermost scroll container or `wheel` item
under the pointer that can still scroll that way, then outward (by the points the platform said
with the event where it said any - a trackpad's swipe on macOS moves the content as far as the OS
asked, its acceleration and momentum in the number - and `WHEEL_SCROLL_POINTS` a notch otherwise;
one function says which, an event at a time, and `item_t::wheel_points` is its frame's sum for an
item that scrolls for itself; and Shift for sideways - which is the **container's** rule: an item is handed the wheel
as the OS reported it, since an item reads the wheel to do something that is not scrolling and
a rotated delta cannot be told from a real horizontal swipe), the pinch (below), repeat (`REPEAT_DELAY`, then `REPEAT_RATE`, as `pressed` again),
a scrollbar track press that grabs the thumb, or beside it pages or jumps (`set_scrollbar_press`). `drag_target` re-keys a
drag's deltas onto another id, so a property label drives its field without the gesture
being written twice. These numbers are configuration, not theme tokens: a `.pdoc` theme has
no business saying how long a double click takes.

**The pinch.** A trackpad's zoom, reported to an item that asked for it with
`item_options_t::pinch`. It has no place of its own - two fingers on a pad are on nothing that is
drawn - so the pointer picks the item at the gesture's **begin**, the innermost one under it that
wants a pinch, and that item keeps the gesture to its end however the pointer drifts under two
moving fingers. Nothing takes one without asking, unlike the wheel, whose scroll containers stand
behind every item that declines it: a pinch scrolls nothing, and a container that swallowed one
would stop it ever reaching the view inside it. `item_t::pinch_scale` is the change since the frame
before - a zoom multiplies by it - and is 1 while a gesture is in flight that did not move this
frame, which is a factor and may be multiplied by blindly; `0` is the different statement that this
item is in no pinch at all. `pinching` is the gesture being in flight, which is what a view that
commits or snaps on release watches. A gesture that begins where nothing wants one is nobody's for
its whole length rather than grabbing an item the pointer later wanders onto. There is no
two-finger *pan* here and there does not need to be: on a trackpad that gesture already arrives as
the wheel.

**The cursor.** `item_options_t::cursor` is the item's own, shown while it is hot;
`set_cursor(context, cursor)` overrides it for a frame, and `cursor(context)` reads back what the
last `end` resolved. The core applies its answer at `end` unless `no_cursor_changes`, and only when
that answer changes - it does not re-assert the arrow over whatever else the app is showing on
every frame - but it *resolves* one either way, so an app that turned the applying off, or that
hosts the core in a window of its own, can still ask. Two rules are the core's rather than any
item's: a **disabled** item is skipped by the hit test, so the cursor over one is whatever lies
behind it and no component has to test for that; and a **scrollbar track** answers the arrow for
itself, over whatever it is drawn on. The tracks lie over the far edge of the content, so the hot
item beneath one is the container's own - a text area asking for the caret - and following it
would put an I-beam on the scrollbar.

`set_cursor` overrides by being *called*, not by its value: asking for the arrow overrides the hot
item too, which an app driving a control with a gesture of its own needs, and which a value alone
cannot say (the arrow is also "nothing asked").

The components speak one language over it: the hand wherever a press acts (every button, in the
frame and on every strip, a check, a radio, a toggle, a link, a dropdown's frame, a slider, a
calendar day, a palette swatch), the caret only where typing lands (which is why a combo field has
one and a dropdown does not), and the axis a thing moves on where a gesture has no target to point
at - a number field and a pane's divider.

A field is **one control from its border in**, so its frame answers what its value answers - a
`_field_gesture_t` of `types`, `acts` or `scrubs` - and the press does the same thing over the
padding as over the value. A number field is the case that makes this matter: it says `resize_ew`
across the whole control rather than promising a caret over the few points around its scrub, and a
press on that padding enters its editor exactly as a press on the value does. A read-only field
keeps the caret when it types (a read-only value is still selected and copied - `copy` is the one
clipboard command the editing core allows there - and the frame is where that selection is begun),
and takes the arrow when it acts or scrubs, because a dropdown that will not open and a number that
will not scrub are exactly what the hand and the axis promise. A control that answers nothing shows
nothing rather than a cursor: a read-only combo drops its chevron, as a read-only text field drops
its clear button. The date and color fields keep theirs, because theirs still open, read-only.

**Floating layers.** A popup, a menu, a tooltip, a modal or an overlay is a floating root
plus the rules of its kind. `open(frame, id, options)` opens one from the next frame (a
request), `begin_floating(frame, id, box, options)` is true while it is open and declares
its content until `end_floating` - the root is named after the layer exactly, so
`element_result(frame, id)` finds it - `close` closes it and its children, `is_open` reads
the table. `begin_floating` follows the popup rule: call `end_floating` only when it
returned true. `open()` owns the rules (the kind, `focus`, `keep_on_outside_press`,
`keep_on_escape`, `keep_without_anchor`); the declaration refreshes the geometry (`anchor_id`
or `anchor_point`, `placement`) when it passes any, so a tooltip follows the pointer, and
options with no geometry in them - `{}`, or a bare restatement of the kind - keep what was
recorded. A layer with neither an anchor nor a point is centred - and since a point at the window's
origin is the zeroed struct too, **a layer that follows a point says so**: `at_point` makes
`anchor_point` an anchor wherever it is. A context menu opened by a right-click on the window's very
corner, a ghost dragged there and a tooltip that follows the pointer to it are all placed beside
`{0, 0}` with it and centred in the window without it; `open_popup_at`, `begin_context_menu` and the
library's own point-anchored layers set it, and an application's does the same. A layer
nobody declares for a frame closes; so does one whose anchor is no longer declared. That rule is
how a tooltip goes away when nothing asks for it again - and it is why a layer that goes without
ever having been declared **at all** is a `layer_never_declared` diagnostic rather than the same
silence: nothing answering an `open` means the two calls computed different ids, and what the app
sees is a control that does nothing. "Answering" is `begin_floating` asking for the id, in any frame
since the open **or in the frame the open was asked in, before the layer was open**: a
tooltip opens and declares in one call, and one whose anchor stops asking in its frame of grace was
answered - nobody wants it now, which is the sweep's ordinary work and no mistake of ids. By kind:
a popup or a menu closes on a press outside itself, its children and its anchor (the press
stops there; one on the anchor is the anchor's own toggle, delivered to it) and on Escape not
consumed deeper; a tooltip takes no input, and **while a menu is open shows only where it was opened
inside the topmost one** - a menu blocks nothing under it, so the control that opened
it stays hovered, and tooltips are drawn above every menu: `open` refuses any other tooltip and an
open one is not declared, so it closes, as macOS shows none while a menu tracks (a popup leaves
tooltips be: a completion list's signature stands beside it; a component's own popup that no menu may have over it
asks `layer_withheld_by_menu(builder)` every frame it would show, as the code view's hover and signature help do); a
modal blocks hit testing beneath it, dims the
frame with the theme's `shadow`, traps Tab and closes only when told (a dialog declares
Escape and Enter as chords, so it can report being dismissed); an overlay is never hit and
never closes by itself. A menu and a modal take focus and give it back when they close - the
modal to its first tab stop the moment it appears, the menu to nothing until Up / Down / Home
/ End walk its rows and Left steps out of a submenu; a popup leaves the field that opened it
focused, which is what a combo's list filtering as the field is typed into needs. Layers are
ordered for drawing and hit testing by kind rank then open order: the frame, then popups,
menus and modals in open order, then tooltips, then overlays (in `BAND_OVERLAY`). A layer
opened from inside another is its child.

**An overlay is declared, not opened.** `begin_overlay(frame, box, options)` / `end_overlay` is a
floating root that is there in exactly the frames that declare it - the first one included - and
keeps nothing between them: what an app draws beside the pointer or beside an element while
something is going on. The thing a hand is carrying, a marker on the slot a drop would land in, a
ruler's read-out. There is nothing to open, close or dismiss, no entrance and no exit, and no rule
ever closes it; it is never hit and never focused, so what is under it takes the press and the
drop, and an item declared inside one is dead, as inside a tooltip. It is drawn over every layer
an app can open and under the core's own drag image and the inspector; several are drawn in the
order they are declared.

```cpp
ui::drag_place_t place = ui::drag_place(frame);
if (place.in_flight && place.inside)
{
    // beside the slot the cursor is on, or at the pointer: the place says which
    ui::overlay_options_t where = {.anchor_id = place.element, .anchor_point = place.point, .at_point = !place.on_focus,
                                   .placement = {ui::side_t::right, ui::alignment_t::start, 4.0f}};
    ui::element_t hand = ui::begin_overlay(frame, {.id = "hand", .width = ui::fixed(32.0f), .height = ui::fixed(32.0f)}, where);
    ui::add_rect(ui::element_render(frame, hand), {0.0f, 0.0f, 32.0f, 32.0f}, {.fill = picture}); // the carried thing's own paint
    ui::end_overlay(frame);
}
```

It stands beside `anchor_id` - that element's rectangle of **this** frame, wherever in the frame
the element is declared: before the overlay or after it, in the frame's own tree or in a layer
(the solve places the layers first and the declared overlays after all of them). **An overlay
whose element is not in the frame is not placed and not drawn**, nor is one whose element a
collapsing row has hidden: a slot scrolled out of a virtual list while its thing is carried on it
is no mistake, and nothing is said about it - the rule every root anchored to an element keeps since
a layer's too. With no element it stands at `anchor_point`, which
`at_point` makes an anchor wherever it is, the window's origin included; with neither it is
centred. The call hands back the root's element, as `begin_box` does, so `element_render` into it
is how a picture is drawn there. **An overlay is never opened**: `open(..., {.kind =
layer_kind_t::overlay})` is refused with `error()` and opens nothing - an open lands at `end`, so
such an overlay was a frame late, and its one caller, the dock's ghost, is the core's drag image
now. `layer_kind_t::overlay` is what a declared overlay's root reports, and the image's.

**What `focus_gained` and `focus_lost` are measured from.** Not `focused` as the resolve finds it,
but the focus the *results* last reported (`_interaction_t::reported_focus`, written at the end of
each resolve). A focus request - `focus`, `focus_default`, a modal handing the keyboard to its first
tab stop - is applied at the end of the frame that asks, so by the next resolve `focused` is already
the requested id and a transition measured against it is no transition at all. Only focus moved
*inside* the resolve (a press, Tab, spatial navigation) would ever be reported. That is what left
every auto-focused field reporting no `activated`, and what left a date field pressed with the mouse
with no recorded reverts, so Escape put nothing back. One consequence for components: a control that
does something on `focus_gained` now sees it for a press that focuses it through a request, so
"the keyboard arrived from outside" has to be asked as a question about its own state - the segment
run puts the caret on its first part only when the press did not already place one.

**Spatial navigation** (`description_t::spatial_navigation`): an arrow key nobody consumed
moves focus to the tab stop nearest in that direction whose rectangle overlaps the band the
focused one projects, scored by the distance along the axis then by the overlap; nothing in
the band leaves focus where it is. A game UI and a gamepad's d-pad want it; a tool does not.

**Gamepad** (`description_t::gamepad_navigation`, which implies `spatial_navigation`). The whole
of it is one sentence: **a pad press is a keystroke.** South is Enter, east is Escape, and the
d-pad and the left stick are the four arrows - each put through the very path a key takes. So a
focused slider steps, a menu walks its rows, a dialog's primary action fires, `no_activation_keys`
opts a text field out of being activated, and not one component had to be told a pad exists. A tool
with the flag on is drivable from a pad for nothing, which is what a kiosk build wants.

Three things are the pad's own. **A pad belongs to the process**, so its events name no window and
every context would otherwise take every one of them: the context that takes a pad is the one whose
window has the *keyboard* focus, since the pad drives what the keyboard would, and none takes it
when no window is focused. **A stick is an axis**, so a direction is a threshold crossing with
hysteresis - in at `GAMEPAD_STICK_ENTER`, out at `GAMEPAD_STICK_LEAVE` on the latched side - polled
at `begin`, because there is no axis event and a pad at rest would fill the queue with jitter; a
thumb rolled across the middle is neutral until it reaches ENTER on the far side, never the
direction it no longer points in. And **a held direction repeats** on the clock a held key does
(the chord it routes says `repeat`, as a held key's does), read from the state rather than from an
event, so it walks through frames with no input at all - and a window losing focus drops it, or a
pad held while alt-tabbing walks the menu it left behind for the rest of the process.

With nothing focused, a direction or south puts the cursor on the first tab stop rather than doing
nothing, which is what every console menu does. That is also why a game turns the walking **off for
play**: a HUD's buttons are tab stops, and the pad is the player's while nothing is being walked.
`set_gamepad_navigation(context, enabled)` flips it while the context lives - on for the pause
menu, off again on resume, in the one context the window has - and `wants_gamepad(context)` says
whether the UI took the pad this frame (a press routed to `pad_buttons`, a direction that moved the
cursor or repeated, south or east that did something), which is what a game reads before it moves
the player.

```cpp
ui::item_options_t row = {.tab_stop = true, .pad_buttons = buttons, .pad_button_count = 1};
ui::item_t chosen = ui::item(frame, box, row);
if (chosen.pad_pressed && chosen.pad_button == application::gamepad_button_t::north) { sort(); }
```

`pad_buttons` is the one door a component gets and the pad twin of `keys`: buttons consumed while
focused, routed innermost first from the focused item, copied at declaration. **South and east are
never in it** - they are the core's, as Enter, Space and Escape are - and declaring either is a
`reserved_pad_button` diagnostic and the button is dropped. North, west, the shoulders and start
have no key twin, so they are what the door is for.

`last_input(context)` says which device the most recent input came from (`pointer`, `keyboard`,
`gamepad`), which is the one thing only the core knows: a HUD prompt says "Press A" or "Click", a
menu's cursor sprite shows only under a pad.

**Threads.** The resolve runs inside `begin` on the main thread; the results table is frozen
until `end` and read by `item` on any thread, a part on a worker included.

### When a context next needs a frame

A ui drawn every frame needs none of this. A tool that is at rest until something happens
(`application::pacing_t::on_demand`, `docs/application.md`) has to be given the frames no event
announces - and **the context says when it needs one**. At `end` every context has worked out the
time it next needs a frame with no input, and a context made while an application is up has
handed it over (`application::request_frame`), so nothing has to be written for the two to work
together:

```cpp
application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand()});
...
ui::builder_t frame = ui::begin(context);
...                                            // declared as ever
ui::end(frame);                                // the context has said when it next needs a frame
float32_t seconds = ui::next_frame(context);   // 0: the next one; INFINITY: none until something comes in; 0 until a context's first frame has ended
```

**Two things ask: the settle, and the clocks.**

*The settle.* One frame after an event is not the picture. Input is resolved at `begin` against
the frame *before*; an item's options are read a frame late; `focus`, `open` and `close` are
requests that land at `end`; a component reads its own solved rectangle back the frame after. So a
frame asks for the next one where

- **its resolve did something** - there was input in its queue, or the resolve's own state is not
  what it found: what is hot, active or focused, a layer, the drag, a repeat it made by itself;
- **what landed at its `end` changed something** - the focus moved, a layer opened or closed, a
  pick-up or a cancel was carried out, a store entry was made, written with other bytes, released
  or swept;
- **the solved tree and its items are not the frame before's** - a rectangle, a clip, what is
  hidden, a scroll container's extent, a thumb, a layer, an item's options.

and frames follow until none of the three holds: **until what the next frame would read stops
changing**, and no count of frames. A click on a button is a handful of frames and then rest; a
menu opening is as many as its entrance takes. **Not where a frame only painted differently**:
nothing reads paint back, so a color that changed owes no frame after it.

*The clocks.* Everything in the core that reads the frame's time asks for the frame it needs:

| what | the frame it asks for |
|---|---|
| `animate`, `spring`, a control's state ramp (`animated_state`), an element easing into its place (`box_t::motion`) | the next, until it has settled |
| a layer on its way in or out | the next, until it is there or gone |
| an eased scroll - `scroll_to`, a notch under `box_t::smooth_wheel` | the next, until it arrives |
| a press held on an item that repeats (`item_options_t::repeat`), a pad's held direction | the one at the repeat's time |
| a drag resting at a scroll container's edge, waiting to arm or armed | the next, while it rests there |
| a drag held over something that springs | the one at the delay - through `drag_sprung` (**Drag and drop**) |
| a pad's stick crossing its threshold - it is polled, and is no event | a frame, said from the context's own update |

A key's repeat is the OS's own event and asks for nothing. A value is asked for by the builder it
was read on, so a part's askings are its frame's once it is spliced and go with a part that never
is.

**`request_frame(builder, seconds = 0)` is the same door for what the library cannot know**: a
frame no later than `seconds` from this one. What an app, or a component of its own, draws that
changes by the clock alone - a `sinf` pulse, a read-out of the time, a spinner while a worker
loads - asks from the frame that draws it, for as long as it wants to be drawn again:

```cpp
float32_t pulse = 0.5f + 0.5f * sinf((float32_t)ui::time(frame) * 6.0f);
ui::begin_box(frame, {.style = {.fill = ui::solid(color_interpolate(calm, alarm, pulse))}});
ui::end_box(frame);
ui::request_frame(frame);          // a picture of the clock: the next frame, every frame it is shown

ui::text(frame, clock_text);       // "14:05"
ui::request_frame(frame, seconds_to_the_next_minute);
```

It stands until that frame and no longer - nothing is cancelled, nothing repeats, the nearest
asked wins, and a frame that still wants one asks again. A time past is the next frame; a time of
no end asks nothing. `ui::delta` after a rest is its clamp, so what advances by it asks for its
frames or stands still.

**What it does not do.** It decides whether a frame is *asked for* and nothing else: nothing skips
a draw because nothing changed, and a loop that draws every frame is exactly as it was. A context
whose window nobody can see hands nothing over - it is not drawn, and a caret must not hold a
hidden process awake; one on no window at all, made under an application, hands over as any does,
being the app's to draw in its frames. A context made with no application - a host with a loop
of its own - keeps its answer for `next_frame`, and **rewinds the main thread's scratch itself**:
`allocator_temporary_reset()` once per iteration, before its frames. Application's
iteration is what rewinds it, so without the call every frame's scratch is kept until the process
ends. And application puts a frame's request down as the frame begins, so **a context that keeps
clocks is declared in every frame its app runs**, or the app asks again from `next_frame`.

**The components ask the same way**: each clock of the component library's
asks for the frame its answer changes in, and only where that answer is drawn.

- **A caret** asks for its next flip, whichever half it is in - and is drawn only where typing
  lands: the element holds the keyboard **and its window has the focus** (`window_focused`). In a
  window without it no caret is drawn and none is asked for, as on macOS and Windows: a window
  behind another application shows no caret. With the focus again it is back solid from that
  frame. A read-only value draws none; the mark a held text drag draws in its place is steady and
  asks for nothing. **A text selection follows the caret's rule**: drawn in `selection`
  exactly where a caret would be, and in `selection_inactive` everywhere else - a code view keeps its
  selections without the keyboard and draws them so, its minimap's marks with them, and a field's goes
  inactive while its window is behind another. One function decides it, for the editing element, the
  code view's rows and the minimap alike; a theme that leaves the token unset draws as before.
- **A tooltip** asks for the frame its delay ends in - the game family's too; a forced `hovered`
  asks nothing.
- **The game family's pulse** asks for every frame it is drawn under its threshold, and **an
  animated sprite** for its next step - a run that does not loop for none once it is at its last.
  Under a motion scale of 0 neither asks: the pulse is drawn at rest, and a sprite's
  picture is motion - a loop at its first frame, a run that plays once settled at its last. An app
  whose animation carries information draws its frames from its own clock through `sprite`. Both
  read the scale through `motion_scale(builder)`, which is the builder's: a part's copy, the frame's
  live value.
- **A calendar** that shows the clock's today asks for the next local midnight, where it draws
  today: the days view's marker and the Today button. A pinned today asks nothing.
- **The code view** asks for its analysis's debounce (`analyse_code` itself has no builder: a
  document analysed with no view in the frame is its app's to pace), for its lexer while the
  frontier is short of the last line it and its minimap draw, and for its find walk while the walk
  is short of the last byte the view draws, and past that only while the strip is open. A language
  provider that publishes from another thread wakes the loop as it does
  (`application::wake()`, or `jobs::run_on_main`).
- **The grid's auto-scroll** asks while an edge is armed and travels: the frame it arms in
  travels nothing, and at a band's end it stands - its seconds held there do not run, and a drag
  resting against the foot of a sheet comes to rest.
- **A dwell that answers yes** (`drag_sprung`) asks for the frame after it: what it is answered
  for - a folder opened, a tab brought forward - is written into the caller's own struct and drawn
  by the next frame.

**The time asked is the time of the change.** A clock that changes at a time keeps that time as a
value (float64, of the frame clock), judges by comparing the frame's time with that very value and
asks for it verbatim with `request_frame_at(builder, time)`: the frame at it is the first to show
the change, and a frame before it - one float64 step before it - shows what the frame before did and
asks again for the same time. A difference narrowed to seconds on its way is a hair early or a hair
late, and a time a hair late is a frame before it that changed with nobody having asked: the one
thing the record may not say. So the caret keeps its boundaries (`origin + k` half-periods, the half
found by comparison), a sprite its steps, a tooltip and the code hover `since + delay`, the debounce
`due`, a held press and a pad their repeat times, and `drag_sprung` the hold's start
(`item_t::drag_hover_since`) and the delay. `request_frame(builder, seconds)` stays for "in about so
long" and is **never late**: the frame's time plus the seconds, rounded toward it. The calendar's
midnight is read off the civil clock, which is not the frame's, so it asks by seconds, narrowed
toward now, and a frame that still finds the old day asks again. **What turns the record into a wait
rounds up** - `next_frame`'s float32 and the ticks the loop waits for - so a wait ends at or after
the time asked; and what judges "was this frame asked for" reads the record (`_frame_asked`), never
`next_frame`.

**What a list keeps of one frame for the next asks for nothing.** A tree, a table and a tile view
whose rows source a drag or take a drop write down what the frame declared and what a drag would
carry, in the frame's own memory - a frame's word to the frame after, kept in a
`state_lifetime_t::frame` entry, which is no term of the settle. A cache an entry keeps (an
editor's laid-out lines) is behind a pointer the entry owns and is never compared. So **a tool
built from the component library comes to rest under `on_demand`**, and `design_system --rest`
is the check: every entry of the gallery, until it asks for nothing within two seconds. Every
tool in `examples/` has a `--rest` of its own beside it: its window hidden, left
alone until it asks for nothing, and exit 1 naming what it was showing where it does not.

The inspector's Timing pane says **why this frame** came: which of the above asked for it, who
asked the nearest and from which line. A tool that never comes to rest is read there. And while
the inspector is shown, a frame that something else asked for is followed by one more: the panes
read the frame *before*, so what they say of a frame is on screen in the one after it.

### The leader

**A modifier tapped alone, then a key, then keys that pick a command** - the platform's command modifier
(`MODIFIER_COMMAND`: Command on macOS; Control elsewhere, since a lone Windows key opens Start and a lone Alt a menu
bar), then Space within `key_seconds`. Never the modifier+Space chord, which the system may take (Spotlight).
`set_leader(context, leader_t)` turns it on, and `set_leader_rows(context, rows, count)` hands the app's table; the app
reads `leader(context)` after `begin` and acts on `command`.

- **The tap** is read from the frame's events in order, by their own `time`: the modifier's down (no other modifier
  held, not a repeat), then its up within `tap_seconds`, with nothing between - any key, button, wheel, pinch, touch,
  focus lost or menu item the bar performed voids it - in a focused window with no drag in play and no input method
  composing. The modifier's keys are passed on as ever; only the key after them is taken. A record a program queues
  with `time` 0 (`ui::queue_event`) is stamped with `now()` as it comes, as application stamps an event pushed with
  none, so its tap is measured by when it really came; a time that is not finite is refused.
- **While open** every key is the leader's before any item, layer or Tab - but for the inspector's chord - and none
  types and none is held (a captured Space never pans). A group's key leads to its rows, a leaf's reports its command
  once and closes; Backspace steps back a level (at none it does nothing), Escape closes, a key no row has is
  swallowed and said. Focus lost, a press anywhere (passed on as itself) and a preedit close it. No timeout.
- **The hint panel is the context's own**, declared at `end` among its own roots - after the drag's image, under the
  inspector - so the app writes nothing for it. Never on the tap alone: once the leader is open, and then only after
  `hint_seconds` with no key, each key starting that rest again, so a sequence typed from memory shows nothing; a key
  no row has shows it at once. It stands at the bottom of its area (`leader_place_t`: center, right or left),
  `LEADER_HINT_MARGIN` (12 points) in from the area's bottom and from that side, at most 70 % of the area's width. The
  area is the window, or what `set_leader_area(context, rectangle)` names in the window's points - above a status bar,
  after an activity bar - read each frame and cut to the window; `{}`, a zero size or an area outside the window is the
  window, and setting it never ends an open leader. It is a popup's sheet - `background_raised`, the theme's corner
  radius and a popup's shadow (`POPUP_SHADOW_BLUR`, `POPUP_SHADOW_OFFSET`, in `shadow`) - with a 1-pixel edge in
  `accent`, so it never blends into the surface under it: the path typed as its title (the leader's key, each key, a group's
  label), then the next keys - groups first, their labels in `accent` with an ellipsis, then leaves, each run by key,
  every key as `chord_label` names it on the person's layout - at most `LEADER_HINT_ROWS`, then "and N more", and the
  unbound key's line in `text_muted`. It takes no input.
- **Sticky Keys** latches a tapped modifier, so the leader cannot open there; and a key the menu bar takes for a
  disabled item reaches nobody, so its chord can look like a tap. The leader is never the only way to a command: each
  row's wants a menu item and an ordinary chord as well.

### The inspector

```cpp
ui::show_inspector(context, true);
bool shown = ui::inspector_shown(context);
// description_t::inspector_shortcut - the chord that toggles it; {} -> F12
// description_t::no_inspector_shortcut - no chord at all
```

Every answer a defect in a tree needs, on screen while the app runs. Turning it on is the
whole integration: `end` declares it, over the app's tree and before the solve, and it reads
the **previous** frame - the last one that was solved. It is a component like any other, built
from the same boxes, text, items and `element_render` an app has, which is the point: if the
core could not express its own debugger it could not express a tool.

F12 toggles it; **Shift+F12** toggles pick mode, so a layer that a click would dismiss can
still be picked. In pick mode the next press on the frame selects the innermost element under
the pointer instead of reaching the app - the picker is a modal-kind layer of the inspector's
own, so the press goes through the ordinary rules and no button lights up under it. A press on
the inspector's panel dismisses nothing, or an open popup could never be inspected.

Seven panes:

- **Tree** - the previous frame's elements in the frame's preorder, indented by depth, one row
  each: name, solved rectangle in points, layer, and a `*` on an item. A filter field types
  over the names. Hovering a row outlines that element on screen; clicking one selects it.
  The selection is kept as the id of the nearest ancestor that has one plus the child ordinals
  from there down - an element index means nothing once the tree is rebuilt, and only a named
  box has an id, while a pick usually lands on an anonymous one.
- **Element** - the selection: its `box_t` as declared (extents, direction, gap, padding,
  alignment, position, overflow), what the solve made of it (rectangle, clip, layer, hidden,
  transform root, virtual), its style with the **origin** of every inherited field
  (`element`, `inherited from <name>`, `theme`), its item record and this frame's results, its
  store entries, and its source as `file:line`.
- **State** - the store by kind with live counts and sizes, then every entry with the element
  declaring it or `orphan`. An orphan count that only grows is a component that never releases.
- **Render** - the app's buffer: primitive count, clips, transforms, texture slots, instance
  bytes, the draws it would take and the texture switches among them (planned exactly as the gpu
  renderer plans its runs, so the number is the number of draws), counts by kind, then the
  primitives by layer and a list of them. Hovering a row outlines that primitive where it is
  drawn, its own transform applied. **The inspector's own primitives are left out** - of the list,
  the summary and the step - unless "own" is on, as every pane does: listed, a hovered
  row's outline, itself the inspector's, was in the buffer the next frame listed, and the pane never
  came to rest under a still pointer. The **step** track draws only the first N of the app's
  primitives - the inspector's own band is never limited, or the track would go with the frame it
  is stepping through.
- **Input** - hot, active, focused, captured, the drag, the text session, `wants_mouse` /
  `wants_keyboard`, the pointer in window points and in the hot item's own space, the layer
  stack, and the chords of the last frame with the item that consumed each (or the core, when
  Tab moved focus or Escape closed a layer, or nobody).
- **Timing** - the microseconds of the resolve, the app's declaration, the inspector's own
  declaration (charged apart, so a heavy pane does not read as a slow solve), the text measure
  pass (and how many leaves went to the workers), the rest of the solve, emission, upload and
  draw, with a 120-frame strip drawn through `element_render` - oldest at the left, this frame
  at the right - plus element, primitive, layer and atlas counts; and **why this frame** came:
  what asked for it - input, what landed at `end`, the solved tree, a clock, `request_frame`, the
  inspector's own one frame - the nearest asker by name and the line it asked from ("When a
  context next needs a frame", above). A tool that never comes to rest is read here.
- **Warnings** - the frame's diagnostics with the element each concerns; clicking one selects it.

The highlight outlines the element at its own rectangle, shades its padding, and shades the
room between it and its parent's content box as four strips at the element's own extent. An
element inside a transform root is drawn under that chain of transforms, so the outline lands
on the pixels the element occupies and not where its local rectangle would put it.

The Element pane's style origins are traced by walking `parent` all the way up, floating roots
included: a popup's scope is the scope of the element that *declared* it, so a walk that
stopped at the root would report "theme" for a color the popup did inherit.

The inspector's own elements are left out of its views unless **own** is toggled, its three
roots (highlight, picker, panel) take the topmost layer numbers, and everything it draws is in
`BAND_INSPECTOR` - so an app drawing between bands can leave it out, or draw only it over a
frame it rendered itself. A context that never shows it declares nothing for it; the phase
timers run either way, which is a handful of clock reads a frame.

## Drag and drop

**A drag is a copy carried by the pointer.** Its payload is the clipboard's - several formats of one
thing, `application::clipboard_flavor_t` - produced by the same provider a Copy uses. An item says
what a drag from it carries (`item_options_t::drag_source`), another says what it takes
(`drop_target`), and the core does the rest: it matches the two, picks the operation, tells the
target while the drag is over it and when it is dropped there, and tells the source what became of
it. Two components that have never heard of each other hand a thing over by naming a format both
know - an asset browser's tile and an inspector's texture slot - and a drag from another application,
or into another window, is the same object with a different origin.

`item_options_t::drag` is the **gesture** and stays exactly that: a slider, a scrub, a canvas pan, a
dock tab and a grid's fill carry nothing. A payload makes a gesture a drag and drop, and only a drag
with a payload reaches a target.

```cpp
// a source: one eager flavour, the asset's id in the app's own format
uint64_t asset = 42;
application::clipboard_flavor_t flavor = {"application/x-myengine-asset", &asset, sizeof(asset)};
ui::drag_source_t carries = {.flavors = &flavor, .flavor_count = 1, .operations = application::DROP_LINK,
                             .image = {.label = "brick.png", .count = 1}};
ui::item(frame, {.id = "tile", .key = asset}, {.drag_source = &carries});

// a target: what it takes, in order of preference
static const char *const formats[] = {"application/x-myengine-asset"};
ui::drop_target_t takes = {formats, 1, application::DROP_LINK};
ui::item_t slot = ui::item(frame, {.id = "albedo"}, {.drop_target = &takes});
if (slot.dropped)
{
    memcpy(&material.albedo, slot.drop.data, sizeof(uint64_t)); // the drag's own bytes, valid this frame
}
```

### The source

`drag_source_t` carries the clipboard's two forms, together or apart. **Flavours** are the bytes
outright, copied at declaration - an id, a path. **Formats** are announced, and `provide` - the
clipboard's own signature, so a source's Copy and its drag are one function - is asked for each
**once, when the drag begins**: in the resolve of the frame the press crosses the threshold in, on
the main thread, into the frame's arena. That is for a payload worth building only if it is dragged,
a selection's paths. A format the provider answers nothing for is absent, as on the clipboard, a
format already carried is not asked for again, and a drag left carrying nothing is a bare gesture.
**`user_data` is read after the frame that handed it over**: the provider is asked in the input
of the frame the threshold is crossed in, with the pointer the frame *before* it declared, so what
it points at must still be there then - whatever the app did in between, a struct of its own
cleared, moved or freed included. Something that lives as long as the app does, or memory of the
frame's own (`frame_allocator`, below); never the stack and never `allocator_temporary()`. A
flavour with no bytes, or formats with no `provide`, are an `invalid_drag_source` diagnostic and
left out. `operations` is what the source allows
(`application::DROP_COPY`, `DROP_MOVE`, `DROP_LINK`; 0 is copy), and `image` is what follows the
pointer - its `count` is what `drag_payload` reports.

The bytes are produced when the drag begins and **never change**: a drag is what was picked up, so
nothing about it can move under a target while it decides.

### The target, and the walk

`drop_target_t` lists the formats an item takes in order of preference and the operations it
performs (0 is copy). The target of a drag is **the nearest item that takes it**, walked from the
innermost element under the pointer out through its parents to its layer's root: the first that is
not disabled, is not the drag's own source, and takes the drag - one of its patterns matches one of
the drag's formats and an operation both sides allow. An item that takes other formats does not stop
the walk, so the item under the pointer need not be the target: a field is a frame around an editing
element, and the frame takes what the element does not. The walk does not leave the layer, so a
popup over a target is not a hole in it.

**`item_options_t::drop_onto` is the walk's one step that is not outward.** A drag an item on the
way does not take itself is offered to the item it names, as if the pointer were over that one -
which is what makes a composite control *one target from its border in*. A field is a frame
around its value: from the frame's padding, its clear mark or its chevron the value is not on the
way out, so the walk alone lights the field only in the band its value fills and loses a drop
anywhere else in it. The frame names its value, and the drag is the value's wherever in the frame
it is held:

```cpp
ui::item_t frame = ui::begin_item(builder, box, {.drop_onto = value_id}); // the value is declared inside, a moment later
```

Everything the drag then is belongs to the **named** item - `drag_over`, `drop`, `dropped`, the
highlight, the image's badge - and its `pointer` is in *its* space, outside its rectangle, as a
held item reads its own past its edges: an editing element answers a point above its line with
the byte under the pointer's x. The rules are few and exact:

- the item's own `drop_target` is asked first, so one field can be two targets - a path field's
  frame takes files and hands text on to its value;
- **one hop**: the named item's own target is what is asked, and nothing that item names in turn.
  A chain has cycles, and a row that wants its field's value can name the value;
- the named item is **in the same layer** as the item that names it. The walk does not leave the
  layer the pointer is in, and a name is no way out of it - a forward out of a modal would be a
  hole in it;
- a name that is no item of the frame, is disabled, is the drag's own source or is in another
  layer offers nothing, quietly, and the walk goes on outward - a value not declared this frame is
  not a mistake. An item that is itself disabled names nobody;
- the dwell is not handed on: `drag_hover` is about the item under the pointer.

That item, and nothing else, gets `drag_over` while the drag is over it and `dropped` when it is let
go there, with `drop`: `format` (the drag's format it is taken in, named as the drag names it),
`data` and `size` (its bytes - the drag's own and never a copy, valid this frame, the one it is
dropped in included), `operation` and `source` (the item it was dragged from, in this context). And
it reads `item_t::pointer` in its own space, as a held item does - it is neither hot nor held while
another item drags, and a drop between, into or after a row is decided from where the pointer is on
it. At `dropped` that is **where the drag was let go**: the events of a frame are walked in order,
and a pointer that moved on after the release - still over the target or not - does not move the
drop. The source is told on the frame the drag ends: `drag_ended`, as any drag reports it, and
`drop_operation`, the operation it was taken with or 0 when nothing took it. A drag never ends as a
click.

### Formats

The target's patterns in its own order, and for each the drag's formats in the source's order: the
first match is the format it is taken in. A pattern is a mime type, `type/*` or `*/*`, and the rule is
**HTTP `Accept`'s** (`format_matches`): a pattern with no parameters takes a format of the same type
and subtype whatever its parameters - so `text/plain` takes `application::FORMAT_TEXT`, which is
`text/plain;charset=utf-8` - while a pattern with parameters takes only those; `type/*` takes any
subtype of that type, the boundary being the `/` (`image/*` never takes `imagex/png`); `*/*` takes
anything that has a name - a format that is no mime type at all included, which any other pattern
takes only as the same text; everything is case-insensitive and the whitespace around `;` and `=`
means nothing. A target that cares about a parameter reads it from `drop.format`.

**A format under `OWN_FORMAT_PREFIX` is taken by a pattern of its own name alone**
(the constant and `application::own_format`) - never by `*/*` or `application/*`. That namespace is the process's own: the lists' record
of a drag (`own_format("list-item")`), a game slot's picture, a dock's tab
(`own_format("dock")`), and an app's own formats that name ids of this process - none of which
comes in from another application either (below). Each is an agreement between a source and a target
that know each other, and a pattern with a star in it is a target that knows nobody: so a target that
takes anything is handed what a drag offers **beside** such a format - a list's drag in the app's own
format and not in the list's record, which it was handed before, the lists announcing theirs first -
or nothing where the drag offers nothing else. A trash inside a dock's panel does not take a tab. An
app's own format under the namespace is taken only by a target that names it. One predicate says what
the namespace is, application's, asked by this rule and by the door that keeps it from coming in from
outside, so the two cannot disagree about a spelling. **A path is not
text**: a source of files offers `application::FORMAT_FILES` (`text/uri-list`, below) and not
`FORMAT_TEXT` as well, or every text field in an application would take every file dragged over it.

### The operation

What both sides allow, then what the platform's modifiers ask for - on macOS Option copies, Option and
Command link and Command moves; elsewhere Control copies, Control and Shift link and Shift moves -
taken when it is allowed; otherwise the first of move, copy and link that is. It is decided again
every frame from the modifiers the frame resolved, so one pressed mid-drag changes `drop.operation`
at once, and the release does what its own event's modifiers say. A target that shares no operation
with the drag does not take it.

### Every end

A release over a target drops it there, and one over nothing drops nowhere. **Escape** - and a pad's
east where the pad navigates, since east *is* Escape there - is the drag's before any item or layer
hears it, as the drag is the innermost thing in play: the source is told nothing took it, and the
release when the button comes up lands on nothing. **Input lost** - the window's focus gone, the
queue overflowed - ends it the same way, and `ui::destroy` ends one in flight. Every path that ends
the gesture ends the drag: one left open would be a payload nobody frees.

**`released` tells a drop on nothing from a cancelled drag.** Both report `drag_ended` with a
`drop_operation` of 0; a release reports `released` as well, and Escape and lost input do not - the
button may still be down. A source for which letting go over nothing means something asks for
`drag_ended && released`: the gallery's movable tree works its dragged row's own after edge that
way, and asking for `drag_ended` alone made Escape perform the move it was pressed to cancel. A
source that says `put_back` is told **`drag_put_back`** beside them where it was let go or put down
over itself: the walk's own answer, of the event that ended it - where the
pointer stands at the end of the frame's events is not that, and a release on itself followed by a
move inside one frame's events read as one over nothing.

**A payload drag outlives the item it began on.** Its payload is a copy and the gesture is the
pointer's, so a source that stops being declared mid-drag does not end it: a row dragged to the
edge of a virtual list scrolls itself out of the window, and a tile's panel goes behind the tab the
drag held open. The drag goes on - the walk, the targets, the release, Escape, lost input, all as
they are - with nothing hovered under it. The source has no result while it is not declared, reads
`held` and `dragging` again when it is declared again (an id is a path: it is the same row), and is
told the outcome only if it is declared in the frame the drag ends in; a source that must be told
keeps itself declared, and anything else asks `drag_payload` (below), which says how a drag ended
to whoever asks. A bare gesture keeps its own rules: its item *is* the gesture, so the item going
ends it, its Escape is its item's (an authoring editor's cancelled drag), and input lost lets
`held` fall with no `released`.

### Held, or carried

**A payload is held or it is carried.** Held, a button is down: the drag began when a press
crossed the threshold and ends when the button comes up. Carried, nothing is down: it was picked
up by a call and it is put down. Everything between the two ends - what takes it, what is lit, the
operation, the dwell, what its source and its target are told - is the same drag, and a target
cannot tell which it was. It is what a pad needs, since a pad can hold no button while it moves a
cursor, what most games do with a mouse as well - click a thing, take it somewhere, click again -
and what a person who uses no pointer drags with.

```cpp
ui::item_t slot = ui::item(frame, {.id = "slot", .key = index}, {.tab_stop = true, .drag_source = &carries, .drop_target = &takes});
if (slot.activated)
{
    ui::drag_pick_up(frame, slot.id); // a click, Enter, Space or the pad's south: the slot's thing is in the hand
}
if (slot.drag_refused)
{
    buzz(); // it was put down where nothing takes it, and is carried still
}
```

(`ui::game::slot` is this shape as a control, with a face, a picture and a count - see "Slots and
the hand" under Game controls, where an inventory is written out whole.)

**Picking up** is a request, like `focus`: `drag_pick_up(frame, id)` is carried out at this frame's
`end`, where the payload is built exactly as a press crossing the threshold builds it, and from the
next `begin` the drag is in flight - `drag_payload_t::carried`, `drag_started` and `dragging` on its
source with nothing `held`, its image drawn. *When* a thing is picked up is the component's to say
and the core has no option for it; so a pick-up is not in the events' order, where a held drag's
begin is, and Enter, Right, Enter batched into one frame is two activations and a carry, not a
carry put down. The item must be declared in that frame with a `drag_source` that carries
something - otherwise it is an `invalid_pick_up` - and it is **refused**, silently, where a drag is
already in flight anywhere in the process (there is one hand), the item is disabled, or its
provider answered nothing. A press still held where a carry begins is over, its release nobody's.

**A carried drag is where the hand is**: at the pointer while the pointer is what the person last
moved or pressed, on the focused item while a key or the pad last moved the cursor. A mouse motion
or any button's press puts it at the pointer; Tab, an arrow that reaches spatial navigation, a
menu's arrows, a pad's direction, and the put-down keys arriving at the focused item put it on the
focus. A *request* for the keyboard (`focus`) moves the keyboard and no hand, and a modifier or a
wheel notch moves nothing. On the focus, the item under it reads `drag_over` with
`drop_t::on_focus`, and its `pointer` is its own middle and names no place in it - a row that
decides before, into or after decides "into", and an editing element pastes at its own caret.
`drag_place(frame)` is the one answer the core's own walk, dwell and image ask - `in_flight`,
`inside`, `on_focus`, the `point` or the `element`, and what is `over` it with which `operation` -
for an app that draws the carried thing itself.

**Putting down**:

- *by the pointer*, the next press of the **left** button, at the pointer. The press is the drag's
  whole: no item is pressed by it, nothing becomes active, the release that follows clicks nothing,
  and it breaks the run of clicks, so pick up, put back, pick up is no double click on the slot;
- *by a key*, Enter, keypad Enter, Space or the pad's south, on the focused item - the key writes
  the hand first, so a thing shown at the pointer is put down on the cursor's item by Enter. With
  nothing focused a pad's south gives the pad its cursor first, and the second south puts down.

It has one of three outcomes. **Something takes it**: that item is `dropped` exactly as at a
release, the source hears `drag_ended` with `released` and the operation. **It is over the item it
came from**, for a source that says `drag_source_t::put_back`: the drag is over with nothing taking
it - operation 0 and `released` - whatever lies behind that item, which is a slot's rule: pressed
twice, its thing is where it was (nothing is lit while it is over its own source). **Nothing takes
it**: it is still carried, the session and its serial what they were, and the source reads
`drag_refused` for that frame - what a game buzzes for. A refused put-down does not move the
keyboard either.

**A press the core spends before any item would see it is no put-down** - on a scrollbar, which
scrolls, and one that closes a popup, which does that and nothing more. And at the pointer a
carried drag is **over nothing there**: no item reads `drag_over`, `drag_place` names no taker and
the image wears no badge, so what is lit is what a put-down would take - a row lit under its own
list's scrollbar would promise a drop and deliver a page of scrolling. One function answers both
the press and the place, so they cannot part. A held drag is not asked: its release is no press,
and let go over the scrollbar it drops on the row beneath, which is lit.

**The other buttons are not the drag's.** They press what they would have pressed, so a slot that
takes the right button hears it while something is carried - a gesture beside a carry, which drops
nothing when it ends. One gesture at a time still stands: while another button holds a gesture a
left press is nothing at all, and the put-down is the next left press after that button comes up.

**What types.** With the keyboard on an item whose typed text is its **value** - a field, an
editor (`text_input` without `type_ahead`) - the keyboard's Enter and Space are that item's own and
no put-down, so a thing picked up with a click is not put down by the first space typed into a
search box; the pad's south puts down there all the same, a pad knowing it is a pad. An item whose
typed text only **finds** something says `item_options_t::type_ahead` - the tree and the tile view
do - and gives all three to the drag: Enter and Space put down, and nothing typed reaches it while
something is carried. Typed text is an editor's or nobody's under a carry, decided where it
arrives in the events' order.

**Ending it without a put-down.** Escape - and a navigating pad's east - ends a carried drag as it
ends a held one, before any item or layer hears the key: the source is told nothing took it, with
no `released`. `drag_cancel(frame)` is that from a call, for a screen that closes while something
is carried: it remembers the drag in flight when it is called and ends that one, and no other,
before anything else in the next frame's input. **Lost input does not end a carried drag** - no
button was holding it, and a window that lost the focus has lost nothing of it. It *sleeps*: the
dwell's clock stands and no edge arms until input comes back - a motion, a press, a key, a pad's
direction - so a tab is not sprung open by a pointer nobody is holding. A carried drag outlives its
source like any payload drag, and ends with its context.

**Whose the input is.** A frame that began with something carried is the drag's: `wants_mouse` and
`wants_keyboard` are true (and `wants_gamepad`, where the context takes a pad), and nothing is hot -
not even the source, which under a held drag still is - so no control lights under the pointer and
the cursor is the arrow, from the very frame that picks the thing up.

**The frame that asked.** A pick-up asked in a frame whose declarations saw no drag is answered by
that frame's declarations, as the first drag to begin after them always was. Asked in a frame that
saw another drag **end** - a release that dropped one thing and a click that picks the next up,
inside one frame's events - it is answered a frame late: until then nothing is lit for it, and a
put-down asks nothing that takes it and so refuses nothing. A held drag begun by a threshold in such
events is answered a frame late the same way. **Its own source answers it all the same**: let go or
put down on the item it came from, a source that says `put_back` puts it back in that frame as in
any. What takes a drag declared in view of the payload, and declarations made in view of the drag
that ended say nothing about this one; the source's word is the drag's own, taken at its begin.
Withheld, a let-go on the thing just lifted read as one over nothing by frame timing alone - a
wire told dropped because a threshold fell in the events another drag ended in.

### What declaration reads

`drag_payload(frame)` is the drag as this frame sees it - its formats in the source's order, the
operations the source allows, the image's `count` and the `source` - or null;
`drag_data(frame, format, &data, &size)` one format's bytes by its name; `drag_offers(frame,
pattern)` the drag's first format a pattern takes. They answer from a snapshot taken at `begin`,
after the resolve's events, and it cannot change for the drag's length - so a part declared on a
jobs worker reads it exactly as the frame does. They answer in every context of the group the drag
began in (`description_t::share`) - with `source` 0 off the window it began in - and in no other;
a window of that group takes its drop as the window it began in would ("Between the windows of a
share group", below).

**From another application.** A file dragged out of a file manager, or text out of an editor, is
the same exchange with a different origin: `drag_payload_t::external`, no `source`,
`application::FORMAT_FILES` or `FORMAT_TEXT` (files where it has files - a path is not text), a copy
and a link allowed. The context whose window it is over begins it, from what `application` holds of
the OS's drag, and ends it; the OS's position is the pointer for its length, so the walk, a
target's `pointer`, the highlight, the dwell and the edge scroll are what they are for any drag.
What is its own:

- **The OS holds it.** No release, key or call of this context ends it: Escape is the OS's and
  arrives as the drag's end, `drag_cancel` leaves it, and the window losing the focus - the state
  such a drag lives in - neither ends it nor puts it to sleep, as it does a carried one. A tab
  comes forward and a list scrolls under a file held over a window in the background.
- **Nothing is hot under it and `wants_mouse` is true**, from the frame it comes over the window
  through the frame that reports its drop. The keyboard is nobody's: `wants_keyboard` is not its.
- **No image**: the OS draws its own. `drag_place` answers for an image of the app's - `point` is
  the OS's position, `inside` false until the OS has said one.
- **The operation is the table's choice with no key held** among what both ends allow: a window in
  the background hears no key, and the OS has already answered for the drag. A target that only
  moves takes nothing from outside; one that takes its own rows as a move and files as a copy says
  both.
- **One hand.** A pick-up is refused while a drag from outside is over any window of the process;
  and one that arrives while something is carried is nothing to the ui - the carried thing is where
  it was.
- **What it carries may not be known until it is dropped.** Where the platform lets a drag be read
  ahead (macOS) the frame it comes over the window shows it, and a target that decides by content
  lights before the release. Elsewhere nothing is shown while it hovers, and the first frame to see
  it is the one after its drop.

**A drop from outside is resolved against declarations that saw it** - never by a frame that saw no
drag. Where no frame has, it is **published for a frame first**: in flight, at the place it was
dropped, over nothing - lighting nothing, dwelling on nothing, scrolling nothing - while every
target declares its verdict, and the frame after reports the drop. The OS finished its side at the
drop, so that frame is not seen, and it is what lets a target that decides by content take a drop
on every platform. Three things lead there: nothing was known of the drag before its drop; a
stalled frame held the whole drag in its events; and what was read ahead was not what was dropped -
the drop is the OS's own, so the drag that was shown ends with nothing taking it, the next frame
publishes what was dropped, and the one after reports it.

```cpp
const ui::drag_payload_t *payload = ui::drag_payload(frame);
if (payload && payload->external)                               // a zone that is there only under a file from outside
{
    ui::item_t zone = ui::item(frame, {.id = "drop files here", .width = ui::grow(), .height = ui::grow()}, {.drop_target = &takes_files});
    if (zone.dropped) { open(zone.drop.data, zone.drop.size); } // text/uri-list: filesystem::uri_list_paths
}
```

**Between the windows of a share group**. A drag begun in one window of an
application whose contexts share a group (`description_t::share`) is one drag in all of them: in
flight in every member's frame - `drag_payload` shows it in each, with `source` 0 off the window it
began in, and `drop_t::source` 0 there too - and where the pointer carries it. Nothing public is
added; the calls, the results and the events are those of one window.

- **Held**, the button keeps the pointer's events the beginning window's, past its edges, so
  `application` says where the drag is as it translates them: the desktop point through that
  window's origin, and the window under it by the platform's answer - on macOS the window server's,
  of the windows it shows, so a window of another application in front of ours is none of ours and
  a hidden window is under no point. **The window the drag is over resolves it**, against its own
  last frame: it lights what takes it, dwells, scrolls at its edges and draws the image, and nothing
  in it is hot. **Let go there, the drop is that window's**: decided by its own resolve - published
  there for a frame first where its declarations had not yet seen the drag - and the source is told
  what became of it by the beginning window's next resolve: in the frame of the drop where that
  window's frame runs after, in the frame after where it ran first. A target carries out a move, so a
  source told a frame later loses nothing.
- **Carried**, nothing holds the pointer: its events are the window's it is over, as a press there
  would be. **The hand is the group's**, each write stamped where its input stands among every
  window's events, so the last word is the last input's whichever window's frame runs last; and a
  put-down is decided by the window its input arrives at, at the place that input says - the pointer
  for a press, the focus for a key. Refused there, the source hears `drag_refused` from its own
  window's resolve. Asleep is the group's too: lost input in one window, woken by input after it in
  either.
- **Escape in any window**, and `drag_cancel` through any member's builder, cancel it - until it is
  let go: a drag let go over another window is being decided there, and a cancel of it does nothing.
- **A window going away**, or only its context, the window kept: the one the drag began in ends it;
  one it is over leaves it over nothing; one whose drop was published there lets it go with nothing
  taking it. The windows a drag may cross are its group's members' as it began, so a window whose
  member has gone is none of its windows, open or not, and nor is one a member was made on since.
- **A window the app leaves out of its frames is asked for one** - `next_frame` says 0 - wherever the
  group's drag moves under it: as its place comes into that window, as the drag begins and as it
  ends, as the hand moves it between windows and as it wakes, and, for the window it began in, as a
  put-down elsewhere is refused. An app
  that begins every member every frame meets none of this; a host with its own loop, or an app that
  leaves a member out, is told.

Two things are the group's frame order, which no window can see past - the frames of a group run
one at a time, and a window knows another's input only once that window's resolve has decided it.
**A window whose frame ran before input in another moved the hand across shows the drag where the
hand was as its own frame began** - its place, what it lights, its image - for that frame alone, and
is right the frame after; two things that end it in two windows inside one frame's events - a
put-down, Escape, a cancel or the input lost - are decided in the order the frames run. And **the other windows know where a held drag is from the iteration after it
begins**: `application` is told the drag may cross at its threshold, which the beginning window's
resolve reaches after that iteration's events were translated, so in that iteration the beginning
window judges its own events by its own window, as one window does - pulled out and let go inside one
frame's events, a drag is over nothing past that window's edge and lands on nothing, and nothing at
all is told in another window. A dockspace takes only its own dock's tabs, so a tab carried into
another window lights nothing there and goes home; an app's drag onto another window's dockspace
lands where its preview stood.

**A drag is visible from the frame it begins in through the frame it ends in.** That last frame is
the one that reports the end - `dropped` on a target, `drag_ended` on the source - and the payload
says so: `ended`, and `operation`, what became of it (the `DROP_*` it was taken with, or 0). The
drag's bytes are that frame's still - the session itself is over the moment the drag ends, so
another can begin in the same events, and its block is kept until the next `begin` and never
copied - so `drop.data`, `drag_data` and the formats all read right in it. Two things depend on
that frame. **An element that exists only while something is dragged** - every "drop files here"
overlay, written `if (ui::drag_payload(frame)) { ... item with a drop_target ... }` - is still
declared in the frame its own drop is reported, and reads it. And anything can learn how a drag
ended without being its source. "Is something being dragged *now*" is
`payload && !payload->ended`; a zone that waits for that to be true is gone exactly when its drop
arrives, nobody reads the drop and the source has been told it was taken - which is the
`drop_target_gone` diagnostic rather than a silence (it is keyed on the target being *declared* in
the frame that reports the drop).

**`began` is the first frame that sees a drag, as `ended` is the last.** A drag shown in one frame
alone - begun and ended inside one frame's events - is both there, and a drag no frame shows is
neither, anywhere. It is the frame's word and **not `item_t::drag_started`**, which is the
gesture's word to its item, said in the frame of its events whatever drag that frame shows. The two
are one frame until one frame's events hold two drags - a stalled frame, one drag let go and the
next picked up - where the frame shows the one that ended and its items say `drag_started` of the
other, which `began` in the frame after or, let go before that frame, in none. So a component that
pairs a beginning with an end takes both from one place: `began` and `ended` off the payload, or
`drag_started` and `drag_ended` off its item. The lists take a drag's selection on `drag_started`,
because it is made from the record the gesture's provider was asked with; the game family's slot
takes all of a carry's words off the payload, because it is told ends it had no result for.

**One frame's events may hold more after the release**, and a virtualised list is where that shows:
a press on the list's own scrollbar, or a wheel notch, behind the release in the same events moves
the list's window before that frame declares, and the row the resolve dropped on may no longer be
in it. **A drop resolved on something the person was looking at is told, whatever the same frame's
events did to the window** - in all three lists: the row or the tile a drop was told on is declared
in that frame wherever the window is, clipped, as the one being renamed is. The tile view reads its
tiles' results at the top of its call, so it knows; the tree and the table declare their rows from
this frame's window and would not, so each writes down which rows it declared - in the frame's own
memory, only where its rows take drops - and in a frame whose drag ended taken, the one frame a
drop can be in, asks those rows which of them it was. Every other frame asks nothing and declares
nothing more. What is still not told is a drop on a row that is **no row of this frame**: its node
gone from the caller's array, or under a folder that has shut, or filtered out. That drag lands on
nothing - the source is told what the resolve said - and `drop_target_gone` says so, truly.

That is what **a target deciding by content** uses: an image slot that takes a texture and not a
sound reads the bytes as it declares and declares its `drop_target` only when it would take them.
One frame behind like every other item option, and harmless, since the bytes cannot change - such a
target lights from the frame after the one the drag began in. **A frame's declarations answer one
drag**: the one they were made in view of or, made with none to see, the first to begin after
them. A declaration made for one drag's bytes is therefore never honoured for another's, however a
hitch batches the events: a press, the threshold and a release inside one frame's events reach only
targets that take any drag (one that decides by content had not seen this one, and declared
nothing); and a *second* drag begun inside the same events as another's end - or after one that
began and ended in them - reaches no target that frame, lands on nothing if it is let go in it, and
is an ordinary drag a frame or two later, once a frame has been declared in view of it. That is the
safe side each time: a drag that lands on nothing is made again, and one that lands on a target
that never agreed to it has moved the wrong thing. For the same reason **a frame shows one drag,
the one its results are about**: where one ends and another begins inside one frame's events,
`drag_payload` shows the one that ended, a target's `dropped` is its, and the source of both - if
they share one - is told its outcome; the new drag is seen from the next frame. The tree view's
rows decide this way (below).

### What a person sees: the image and the highlight

**The image** follows the pointer while a drag with one is in flight: the source's `drag_image_t`,
which is **data, and the core draws it** - a sheet holding the picture in a `DRAG_IMAGE_PICTURE`
square, or the icon when there is no picture - **at the label's size and in line before it** where
there is a label, as a tab, a tree row and a menu draw an icon beside words, and in that square
where the icon is the whole image (a large glyph beside a line of text
reads as two things) - the label cut at `DRAG_IMAGE_WIDTH`, the `count` in a
pill when it is above 1, and - while the drag is over something that takes it - a badge for what
letting go would do: a plus for a copy, a link for a link, and nothing for a move, which is what a
drag does unless told otherwise. The label and an icon standing in for a picture are drawn in
`label_color` and the label in `face` where the source says them - `{}` is the core's own, the
theme's `text` and the inherited face - which is how a dock tab's image is the tab in its own
paint; copied when the drag begins, as the label is. Data and not a callback, so
it is the same for every source and so a window that did not begin the drag can draw it.
`{}` draws nothing at all; what the picture's paint refers to must outlive the drag, as the icon's
set must.

The sheet's corner is `DRAG_IMAGE_OFFSET` points right of and below the pointer - clear of the
cursor and of what is under it - and exactly as far on the pointer's other side where the window
ends: left of it at the right edge, above it at the bottom, both in the corner. The badge is on
whichever corner is then nearest the pointer. It is a root the core declares for itself at
`end`, as the inspector declares its own: over every layer an application can open, under the
inspector, never hit - what is under it still takes the drop - and declared only while a drag is in
flight with the pointer in the window. An application that never drags pays nothing for it.

**On the focus** - carried, with the hand on the cursor's item - the image stands beside that
element instead: on its right where there is room, on its left where only that has, and where
neither has, **inside the element's far corner**, its edge on the element's edge and inset by the
same `DRAG_IMAGE_OFFSET`. Beside a *point* the roomier side is at least half the window, so capping
the sheet there is right; beside an *element* both sides can be nothing - a tree, a table and a
tile view are each one focus stop that fills its pane - and capped there the sheet was a sliver
against the window's edge. A thing held over the corner of what the cursor is on is where a game
draws it over a slot anyway. An app that wants its own picture draws one from `drag_place` in an
overlay (above) and gives its sources no `drag_image_t`.

**The highlight** says "here" on the item that takes the drag under the pointer: an `accent` border
`focus_ring_width` wide and an `accent` wash at `DROP_HIGHLIGHT_WASH` over its content. The border
is **inside** the item's rectangle - a ring outside it is cut away by any container the target
fills, and a drop target is as often as not a whole pane - and both are drawn after the item's own
subtree and its own scrollbar thumbs, so they are over everything inside its rectangle and the
border runs unbroken across a thumb at its far edge; the thumbs of a container the target is *in*
stay over it, as they are over everything that container scrolls. One target at a time, so one
highlight. An item that says "here" its own way asks for `no_drop_highlight`: a row of the tree
view does, because a drop on a row is before it, into it or after it, and that is a line or a tint
the caller draws from the row's pointer.

**Another element lit in the item's place** (`item_options_t::drop_highlight`): an element's
id, and the core draws its highlight - the same wash and ring - on that element's rectangle and
corners, not the item's. 0 is the item itself; a name no element of the frame has lights nothing;
`no_drop_highlight` wins. The item decides by this frame's declaration, so the frame it changes its
mind lights by the new word. What a row asks that hands its drop to the container it stands in. The
element lit is usually a box drawn over other items, which must not take the pointer from them:
**`box_t::no_hit`** - drawn, and passed by the hit walk with its whole subtree, for a press, the wheel
and a drag's place alike, so the items beneath it are reached as if it were not there (an item
declared inside one is unreachable by the pointer).

### The dwell, and the edge scroll

Two things a drag does to what it is held over without being dropped on it, and both exist so that a
drag can reach something that was not on screen when it began.

**The dwell.** An item with `drag_hover` is told how long a payload drag has been held over it,
**whether it takes the drag or not**: `drag_hovered`, `drag_hover_time` (seconds since the drag came
onto it; 0 again when it leaves and comes back) and its `pointer`, on the innermost such item under
the pointer. A tab is no target - nothing is dropped on it - and comes forward for one; a folder
opens; a menu drops down. *What* opens, and after how long, is the component's: it compares the
time with `DRAG_SPRING_DELAY`, and the core opens nothing. Never the drag's own source (a folder
carried over itself does not spring open), never a disabled item, and only under a drag that
carries something. And **only the drag the frame's declarations answer** (above), which is the
target's own rule and for the target's reason - an item may ask for `drag_hover` in view of what is
dragged: a drag begun in the same events as another's end is held over nothing until a frame has
been declared in view of it, as it lights nothing and is dropped on nothing. So an item is never
`dropped` and `drag_hovered` in one frame, and a drop's `pointer` stays the release's.

```cpp
ui::item_t tab = ui::begin_item(frame, {.id = "archive"}, {.drag_hover = true});
...
if (tab.clicked || ui::drag_sprung(frame, tab))
{
    selected = archive; // the drag is still in flight, and the panel it opened can now take it
}
```

**`drag_sprung(builder, item, seconds = DRAG_SPRING_DELAY)` is that comparison, and the one place
the dwell asks for its frame.** A drag resting over a shut folder moves nothing and sends no event,
so in a tool that waits for a reason to draw (above, "When a context next needs a frame") no frame
would come at the delay to open it: where the answer is *not yet* and the dwell's clock is running,
`drag_sprung` asks for the frame at that time. `item.drag_hovered && item.drag_hover_time >=
seconds` read off the item answers the same and asks for nothing - it is answered when something
else next draws. So a component asks only where it would act on the answer: the tree for a shut
folder its rows could take the drag under, a tab that is not in front. A carried drag asleep
through lost input has no clock running and asks for nothing.

**The edge scroll.** A drag that rests at the edge of a scroll container scrolls it, which is how a
person reaches a row at the far end of a list. **Resting at the edge is the trigger and the band
inside it is the steering.**

*The trigger.* Each frame, on each axis, the core asks what the pointer is resting at: the innermost
container under it - on the walk out from what the pointer is over, the one a drop target is found
on - that can still scroll towards an edge the pointer is within `DRAG_SCROLL_TOLERANCE` of. An edge
that has been the answer for `DRAG_SCROLL_DELAY` is *armed*, and the wait starts again whenever the
answer changes: another container, the other side, deeper than the tolerance, out of the container
or the window. The wait is counted from the frame after the one an edge is first the answer in - a
frame's delta is the time that passed before it, when the pointer was somewhere else. So a drag that only **crosses** an edge - out of a list onto the tab above it,
through a sidebar to the pane beyond - scrolls nothing: anything faster than 48 points a second is
through the tolerance before the delay is up, and slower than that is a rest. Neither does one that
**begins** there: a row picked up from the foot of its list is not scrolled away before the hand has
moved. Armed on arrival, a list lurched by a frame or two of travel every time a drag passed through
its edge.

*The steering.* Armed, the container scrolls from the frame after the one it arms in - that frame
takes nothing, neither the seconds held nor the travel - at a rate that rises with the square
of how deep into the `DRAG_SCROLL_BAND` the pointer is - from `DRAG_SCROLL_SLOWEST` at the band's
inner boundary to `DRAG_SCROLL_EDGE` at the edge - so most of the travel is fine control; and held
within the tolerance of the edge, the seconds there since it armed raise the edge's own rate towards
`DRAG_SCROLL_FASTEST` over `DRAG_SCROLL_DWELL`, which is what a drag against the end of a long list
has left to ask with. Back in the band that clock is put back, so the band is the brake as well. The
band is live only once the edge is armed, because a row at a list's edge is a row a person wants to
drop on like any other, and a band that scrolled it away from them would be the list refusing the
drop.

*Letting go.* An armed edge is kept by the question it was armed by - the container is still on the
walk from what is under the pointer - while the pointer is in the band and there is somewhere left
to scroll to. It lets go at the band's inner boundary; when the pointer leaves the container or the
window; when something comes between them, a menu a dwell dropped down over the list being what the
drag is over now; when the container reaches its end; and with the drag. **A container at its end
hands the edge to the one around it after that one's own wait**, if the pointer rests at that one's
edge too: a beat between the two, and right - it is a second container, which the person has not
asked yet.

Both axes, each with its own edge and its own clocks; points a second against `ui::delta`, the
clamped one, so a hitch does not teleport the list and a held clock neither arms an edge nor scrolls
from one. It needs nothing from the container - any scroll container is scrolled by a drag over it -
and a gesture that carries nothing scrolls nothing here unless its item asks.

**A gesture that asks: `item_options_t::edge_scroll`.** A marquee, a selection dragged out across a
list: a bare `drag` whose item says `edge_scroll` is scrolled by the same function, with the two
differences that follow from one sentence - **a gesture belongs to the item it began on, where a
drop belongs to what is under the pointer.**

- *The container is the gesture's own*: the innermost scroll container that can still scroll that
  way on the walk out from the **item** that holds the gesture, whatever the pointer has wandered
  over. (An item that is its own scroll container - a virtual item, which is what a tile view is -
  is where that walk begins.)
- *Past the edge counts as at it.* A drop that leaves a container has gone somewhere else, and its
  edge lets go; a gesture carried out beyond its view - out of the window too, the held button
  still saying where it is - is asking for more of that view. Out there the points past the edge
  are the edge's second input beside the seconds held: its rate rises towards `DRAG_SCROLL_FASTEST`
  with the larger of `held / DRAG_SCROLL_DWELL` and `past / DRAG_SCROLL_REACH`, so holding still
  reaches in the dwell what `DRAG_SCROLL_REACH` points outside reaches at once.

Everything else is one rule: the stay arms it - at the edge or past it, since a gesture that
brushes an edge has not asked either - the band inside the edge steers and brakes it, it lets go at
the band's inner boundary and when there is nothing left to scroll to, and its state is the
gesture's and ends with it. It asks nothing about the window. A payload drag from an item that
says `edge_scroll` scrolls by the payload's rule, not this one. (The data grid and the code editor
keep their own, measured in rows and lines.)

While a list scrolls under a held drag the lit row is one frame of scroll behind the pointer, and a
release takes the row under the pointer in the last picture; out of the band, where the list stands
still, the two are the same row from the next frame. **The same holds where a tree's own rows
change under the pointer**: a folder that springs open is flattened shut in the frame it opens - a
row's spring is decided after the rows are - so the frame after lights a row against the layout it
is itself replacing, and a release then takes the row that stands there now.

**The wheel still scrolls under a drag, and the two add up.** Rolling the wheel is the commonest way
a person scrolls the list they are carrying something to, so a notch in a frame the edge is also
scrolling in is applied first and the edge's travel is added to where the container then is - the
store's own offset, a float64 of points, which is also what keeps a slow scroll exact millions of
points down where the solved offset, a float32 of pixels, steps by whole points. An *eased* notch
(`smooth_wheel`) is an animation, and a drag that scrolls its container cancels it, as `scroll_to`
says of every animation.

Because **a payload drag outlives the item it began on**, the row a drag started on scrolling out of
a virtual list by this very scroll does not end it.

**Under a carried drag** the dwell is asked at the *place*: at the pointer, or on the cursor's
item - a tab the cursor rests on comes forward as one under a held drag does - and its clock stands
while the drag sleeps through lost input. **The edge scroll is the pointer's alone**: a cursor
that moves by focus is brought into view by the focus move, as it always was, and an edge means
nothing to it, so a thing carried on the cursor never scrolls whatever the pointer happens to be
resting in.

**One answer to "is the pointer in this window".** The target, the dwell, the edge scroll, the
highlight and the image all ask the same one - whether the window has the pointer at all, and the
pointer's position against the window, since a held button keeps the pointer captured and its
position goes on arriving from outside - so a drag carried out of the window lights nothing, opens
nothing, scrolls nothing and draws nothing, all at once, and one let go out there is dropped on
nothing.

### What the components do with it

The core carries a drag and matches it; three things in the component library are on the receiving
side of one without an app writing anything, and each is described with its component:

- **every element that takes typing takes dropped text**, as a paste at the point it is let go
  (**Fields**, "Text dropped into a field");
- **a dock tab comes forward** under a payload drag held over it, so a drag reaches a target in a
  panel that was behind another (**Docking**);
- **a tree's rows** carry the app's own formats, take the app's, and its shut folders open under a
  drag the tree takes (**The tree view**).

And two fields exist to be dropped on: a **path field** takes a file, and a **reference field** -
an asset slot - takes whatever the app says is a value it would hold (**Fields**, "Path fields" and
"Reference fields").

### Files

Files travel as `text/uri-list` (RFC 2483): file URIs, one a line, CR LF after each - what every OS
drag and every browser carries. `filesystem::file_uri` writes a local path as one (RFC 8089, every
byte outside the unreserved set percent-encoded, so a space, a `#`, a `%` and UTF-8 survive);
`uri_list_from_paths` builds the list a source of files offers, and `uri_list_paths` reads one back
into local paths, skipping comments, other schemes, files on other machines and malformed escapes.

## The components

The library's controls, built on the *public* engine above and nothing else: a button is
`item()` plus a `style_t` plus the render buffer, and an app writing a control of its own has
exactly the same surface. There is no private hook behind which pyco base's own components are
built - that is the point.

Three things a component reads before it declares anything:

```cpp
const ui::theme_t &tokens = ui::theme(frame); // the context's, valid for the frame
float32_t height = ui::control_height(frame); // the theme's, for the scope's control size
float32_t size = ui::font_size(frame);        // the scope's, resolved
```

There is no scale in a component and no rounding: the API is points and the solver snaps to the
device's pixels. `format(frame, "...")` prints into the frame's arena, which is what a label, an
id or a line of text built at declaration uses - so no component takes a format string, and a
format string is never mistaken for a literal.

**`frame_allocator(frame)` is that arena as an allocator: memory with the frame's own lifetime.**
What is allocated from it stays addressable through the whole of the next frame - as long as the
tree the builder declares - and is never freed by the caller. It is for what the core reads
*later than the call that hands it over*: a `drag_source_t::user_data` is read in the next frame's
input, when the caller's stack and `allocator_temporary()` have long gone and the app may have
cleared or moved whatever struct of its own the pointer could have been kept in. The tree's rows
are the case it was added for: each hands the core a record naming its row, and the app is free
to do anything to its `tree_t` before the core reads it. A part's builder answers the part's own
arena, which the frame it is spliced into holds exactly as long. Allocate from it only while the
builder is open.

**Text.** `text()` is the core's primitive; `text_muted`, `text_disabled`, `text_colored`,
`text_wrapped` and `heading` name the common styles over it, and a caller's own `style` wins over
the convenience's, as `merge_style` does everywhere. `separator()` is a `fixed(pixels(1))` rule in
`divider` **across** the parent's direction: full width in a column, full height in a row.

**Icons.** An icon set is the baked `shapes::figure_set_t` itself - normally the `set()` of a
header `pyco_add_icons` wrote - and there is nothing to register with a context:

```cpp
const shapes::figure_set_t &set = ui::builtin_icons();
uint32_t index = 0;
ui::icon_index(set, "trash", &index);
ui::icon(frame, set, index, {.size = 20.0f});
ui::icon(frame, set, "trash");            // by name; a miss draws nothing
```

The paths are rasterised into the text atlas at the exact pixel size they are drawn at and cached
by set, index and size, so a set costs only what is drawn and a Retina window gets a genuinely 2x
icon. An icon with no size takes the scope's font size, which is what keeps it the size of the
label beside it, and its paint falls through to the scope's text color - so an icon inside a
primary button or a disabled row takes that row's color without being told.

**A figure of its own aspect, turned and mirrored**: `width` and `height` are the
figure's box as unturned - a symbol at its own viewBox, which `shapes::figure_size` reads from the head of
its bytes - and `turn` and `mirror` turn its outline before it is rasterised, so it is crisp at every turn
and zoom. The element is the box turned: height by width under a quarter or three quarters, as a diagram
node's footprint is, and the order is `diagram::place`'s - mirrored first, then turned clockwise:

```cpp
vector2_t box = {};
shapes::figure_size(symbols, resistor, &box); // its viewBox, 60 x 20
ui::icon(frame, symbols, resistor, {.width = box.x, .height = box.y, .turn = rotation_t::quarter, .mirror = true});
```

A square icon keeps the atlas entry it always had; any other height, turn or mirror is an entry of its own.
Past one entry - a page less its padding, 1023 pixels on the default page - an icon is cut into tiles that
each fit, each with a one-texel apron on the sides it shares, as a path is. `ui::icon_set_t`,
`ui::add_icons` and `MAXIMUM_ICON_SETS` have no counterpart here: they existed because imgui could
only draw an icon as the glyph of a font it knew about.

**Buttons and checks.**

```cpp
if (ui::button(frame, "Save", {.kind = ui::button_kind_t::primary})) { ... }
ui::icon_button(frame, set, index, "##close", {.kind = ui::button_kind_t::ghost});
bool menu = false;
ui::split_button(frame, "Build", &menu);
ui::button_group(frame, labels, count, &selected);
ui::button_group(frame, set, icons, labels, count, &selected);   // an icon of `set` before each label
ui::checkbox(frame, "Shadows", &shadows);
ui::radio(frame, "Linear", &filtering, 1);
ui::toggle(frame, "Fog", &fog);
ui::link(frame, "Documentation");
ui::badge(frame, "3", ui::badge_kind_t::accent);
ui::avatar(frame, "Ada Lovelace");
```

A label carries the control's id exactly as it did on imgui: everything before `##` is drawn, the
whole string names it, so `"Save##2"` is a second Save and `"##close"` is an icon-only square.
`button_options_t::key` is combined with the label for a control in a loop over rows.

**A person's text is not a name**. A desk's name, a file's, a branch's can be anything - "LF", `a##b`,
`##x` - so a control that shows one is given an `id`, the programmer's own name for it, and its label is then only
text: shown whole, never cut at `##`, its accessible name and tooltip the whole of it, and naming nothing. The
control is `id(builder, id, key)`, which is also what every door that asks about a control afterwards is given (a
focus request, a popup's anchor, `gradient_editor_selected`). Two of one `id` in one parent need two keys, as any
two elements of one name do; the frame's `duplicate_id` says so.

```cpp
ui::statusbar_item(frame, set, folders, desk->name, {.key = desk->handle, .id = "desk"}); // never "LF"'s element
ui::dropdown(frame, "Branch", names, count, &chosen, {.item_id = "branch"});            // two "main"s are two rows
ui::menu_item(frame, file->name, {.key = file->handle, .id = "recent"});
```

Every control whose options carry `key` carries `id`, and so do `toolbar_button_t`, `actionbar_item_options_t`,
`statusbar_item_options_t`, `menu_item_options_t` and `dropdown_options_t` (`item_id` for its items). A check box, a
radio, a toggle, a link, a badge, the date fields and a property row keep the programmer's form for now. With an `id`
given, a control that draws no label is given `""`, not `"##..."`, which would now be drawn.

The state a face is painted in is read **before** the box is handed over:

```cpp
ui::box_t box = {.id = label, .height = ui::fixed(height), .disabled = options.disabled};
ui::item_t before = ui::interaction(frame, box);   // resolved at begin, for the box about to be declared
box.style.fill = face_for(before.state);
ui::item_t result = ui::begin_item(frame, box, ...);
```

`item()` reports the resolved state only *after* the box is taken, and a hover that arrives a
frame late is a defect - so `interaction(builder, box)` answers from the resolve for the box
about to be declared: the id `item()` will give it, and its state with the box's own `disabled`
and `forced_state` folded over the scope exactly as `item()` folds them, so what a control paints
for is what it is then told. That is also what removes the wrapper element a control would
otherwise need to carry its own paint, and it hands a control last frame's `rectangle`, which is
what a slider turns a pointer position into a value with. `interaction(builder, id)` is the raw
form for a caller with an id and no box (a row keyed from a loop); it folds the current scope
alone, so ask it under the scope the element is declared in.

`theme(builder)` is the frame's tokens, fixed from `begin` to `end`: `set_theme` takes effect at
the next `begin`, as `set_scale` does, so a theme switcher declared inside the frame changes the
frame after it, and `theme(context)` reports what was set.

`button_options_t::disabled` disables one control without a scope: a box's `disabled` and
`forced_state` describe the element itself as well as its descendants, so the item takes no press
and draws disabled. The rule for the set: a control whose options carry `disabled` can be
disabled alone, every other control (the checks, a link) by its scope - a box declared with
`.disabled`, which is also how a whole form is. `pill()` is a corner radius past half the box's
smaller extent, which the draw clamps - a badge stays a pill at any size without its height being
known at declaration.

Changed from the imgui engine, on purpose: a check box, radio and toggle draw
the focus ring around the whole row - box and label, the item - where the imgui engine ringed the
glyph alone; the ring is the core's and it outlines the element that has focus. A split button
under a scope that forces `focused` rings both of its halves, as before. `button_options_t::tooltip`
is stored as the button's accessible name where its label draws nothing (an icon-only button) and
is shown by the tooltip layer when group 7 lands.

A check box, radio and toggle are one control row tall with the glyph centred in it - the height
every other control takes - so they line up with the field beside them and sit in the middle of a
property row rather than at the top of it. The glyph is a fraction of that height and is never
what the row is measured by.

The tag input changes one thing on purpose: **leaving the field commits what is left in the
entry.** On the imgui engine the typed text stayed there, invisible behind the chips beside it and
lost the moment the struct was reset.

**Focus rings.** The ring is drawn for keyboard focus, and for a scope that forces `focused`: a
gallery or a screenshot has no keyboard to focus with, and drawing as focused without the ring is
not drawing as focused. Every preset ships `focus_ring_width = 2`, which costs a mouse user
nothing because a click never raises a ring.

**Fields.** One anatomy for every field in the library:

```
[ swatch | leading icon | leading text ]  the value  [ trailing text | icon | steppers | clear | chevron ]
(the leading slot is a control in the fields that open a layer from it - a color field's swatch, a
 date field's calendar, a time field's clock - where every other slot is a decoration)
```

in `surface` / `border` / `corner_radius`, with the set's hover, focused, disabled and invalid
treatments, drawn once - so a field is only "what goes in the middle" and the decorations stay
*options* rather than a component per combination:

```cpp
char name[64] = "";
ui::field_event_t event = ui::text_field(frame, "Name", name, sizeof(name), {.placeholder = "Ada Lovelace"});
if (event.committed) { /* Enter, or focus left after an edit */ }
ui::search_field(frame, "Filter", query, sizeof(query));                       // the icon, the clear button and the placeholder, filled in
ui::text_field(frame, "Site", url, sizeof(url), {.leading_text = "https://"}); // a prefix
ui::text_field(frame, "Mass", mass, sizeof(mass), {.trailing_text = "kg"});    // a suffix
ui::field_message(frame, ui::field_message_kind_t::error, "A name is required.");
```

`field_event_t` is the return rather than a bool: `changed` is live (every keystroke), `committed`
is Enter or focus leaving after an edit - where an app groups an undo step or writes the value out
- `cancelled` is Escape restoring what the edit began with, and `activated` / `deactivated` are
the keyboard arriving and leaving. A bool cannot say those apart.

**A search's options sit inside its field** (`toggles`, up to `FIELD_TOGGLES`): match case, whole
word, a pattern - small squares of letters in the trailing edge that light while on, the code
view's find strip's own, by one door. A press, or a toggle's `chord` typed while the field has the
keyboard, sets its bit in `field_event_t::toggled` for that frame - never an edit of the text - and
the app flips `on`, so a toggle that means more than a bool stays the app's to answer:

```cpp
ui::field_toggle_t toggles[] = {{.id = "case", .letters = "Aa", .tooltip = "Match case", .on = match_case},
                                {.id = "regex", .letters = ".*", .tooltip = "Regular expression",
                                 .chord = {application::key_t::r, application::MODIFIER_ALT | application::MODIFIER_SUPER}, .on = regex}};
ui::field_event_t typed = ui::text_field(frame, "##query", query, sizeof(query), {.toggles = toggles, .toggle_count = 2});
if (typed.toggled & 1u) { match_case = !match_case; }
if (typed.toggled & 2u) { regex = !regex; }
```

**`changed` can come a frame before `activated`.** A drop and the clear button both edit a field
that does not have the keyboard and then bring it: the value changes in the frame of the drop, and
the keyboard arrives in the next. So an app that keeps a "before" value for its undo keeps the
value as of the last `committed` - never as of `activated`, which for these two is already after
the change.

**`auto_focus` takes the keyboard as the field appears** - a rename prompt's name, a dialog's first
field, the row a "New..." just added. It is asked for on the first frame the field is drawn, and
again whenever the field has gone away and comes back, and on no frame after: a person who pressed
elsewhere is not pulled back. The keyboard arrives as it does by Tab, so the ring shows. A disabled
field takes nothing, and nothing is left waiting for the frame it is enabled in; a read-only one
takes it; of two that ask in one frame the one declared last has it. Every field that has the option
follows the one rule - `text_field`, `text_area`, `combo_field` (the list stays shut), `color_field`
(the hex slot, or under a channel model the run's first channel with its number selected),
`date_field`, `date_range_field` and `time_field` (the run of parts, its caret on the first).

**`focus` takes the keyboard this frame, on the app's word** - a key of the app's that puts the person in a field
after it has been drawn (a key that goes to a commit box, say). Every frame it is set the field asks, through the same rule
and the same way as `auto_focus` (as by Tab, the ring shown, the same element taking it), so an app sets it for one
frame. A disabled field takes nothing, and of two set in one frame the one declared last has it. The element that takes
the keyboard stays the field's own: no id crosses to the app. On the same seven fields.

**`passed` names chords the field leaves alone** - `text_field` and `text_area`, each chord its exact key and
modifiers. A finder's field passes Up, Down, Enter and Escape to the list around it.
- **They are never declared**, whichever rule would have declared them: the keymap's, Escape while edited, a host's
  extra binding. So none of them edits, reverts, says `cancelled` or says `committed`.
- **They go on outward**, as any chord a focused control does not declare: to the nearest ancestor whose item
  declares it in `keys` (a pane's, a dialog's), and past those to the core's own rule.
- **Exact chords only:** passing Up leaves Shift+Up the field's, a selection to the start.
- **`committed` on the keyboard leaving after an edit** is no chord's, and is still said.
- **At most `EDIT_PASSED_CHORDS` (16)** are read: a window's keys - its rows walked, its pages, Enter, Escape, Tab both ways - with room. More is said once (`diagnostic_kind_t::too_many_passed_chords`), and
  the rest are the field's.
- **The reference picker's search uses the same door:** its panel is an item that declares the four chords, and the
  search passes them to it.

The states that are not the pointer's are options too. **`read_only` is not `disabled`**:
read-only keeps full-strength text, focus and selection, because copying a value out of a field is
the point of it; disabled dims and cannot be focused at all. **`mixed`** is a multi-selection
whose values differ - an em dash stands in for the value while the field is idle, and the first
edit replaces the whole value rather than adding to one of them. So **the press that brings the
keyboard to a mixed field selects the whole value** rather than placing a caret: the person pressed
on the em dash and not on the value's characters, so the byte under the pointer names a place in
text they never saw - and a caret put there typed `7` over "many" as "7many". It is still a press:
dragged, it selects from where it landed. And **an edit over the stand-in is `changed` whatever it
leaves**: the value held is one of several the person was never shown, so the very value it holds,
pasted or typed over the dash, is the edit that makes them one - and `changed` is what an app
applies a selection's edit on. That is every field with a `mixed`: the text field, the number and
vector fields (an edit that reads as a number), the color field (a hex or a channel typed, a color
picked), the reference field (a drop, a pick). Escape is no edit - it puts back - and `committed` is
said as for any field. **`invalid`** turns the border
and the trailing mark to `error` and keeps the field exactly one row tall; the message is
`field_message`'s, because a field that sometimes takes two rows breaks every grid it sits in.
**`password`** draws one bullet per grapheme (an IME's preedit is not shown in one).
**`accent_line`** is a strip down the leading edge, at the very edge so it costs the value no
width - what a vector field's axis or an overridden property is marked with.

Where the imgui engine measured the trailing edge twice - once to hold the room back, once to fill
it - and handed the caller a content rectangle it had to keep its hit target out of, the frame is
a row box: the decorations are its children, the value is the grow child between them, and two
items that do not overlap cannot swallow each other's presses.

**A text area** is the same frame with rows instead of a row:

```cpp
char notes[512] = "";
ui::text_area(frame, "Notes", notes, sizeof(notes), {.rows = 4, .wrap = true});
ui::text_area(frame, "Description", about, sizeof(about), {.rows = 2, .maximum_rows = 8, .wrap = true});
```

Enter is a newline here rather than a commit - the same rule as a field's, read the other way
round: what the editor refuses is the field's, and a text area does not refuse it. `rows` is what
it shows and `maximum_rows` lets it grow with its content between the two, keeping one empty row
past the text (room to type, and the row the next keystroke needs a frame before the arithmetic
can see it) and scrolling at the cap. `wrap` breaks long lines at the width the frame gave it, so
the rows it grows by are the rows it draws; without it the lines run on and the area scrolls
sideways. **A width that has run out is still a width**: an area squeezed until its value has no
room at all goes on wrapping, as it would at a pixel - a word a line - where its wrap width at 0
once read as "does not wrap" and the area laid its lines out whole at the very width it was
narrowest. (The frame an area first appears in has no solved width yet, and that one frame is
unwrapped.) `tab_indents` makes Tab a tab instead of the way out to the next control.

**The command key with Enter is the area's submit** (⌘↩ on macOS, Ctrl+Enter elsewhere: `application::MODIFIER_COMMAND`,
keypad Enter too): `submitted` is true that frame, and the chord inserts nothing, so a message box sends and a commit box
commits from the field itself. Plain Enter is still the newline. A one-line field has no `submitted`: its Enter is
`committed`. A grid cell, multi-line too, has no submit either: only a text area declares the chord, so in any other
element it goes on to whatever around it declares it.

```cpp
ui::field_event_t sent = ui::text_area(frame, "Message", message, sizeof(message), {.rows = 2, .maximum_rows = 8, .wrap = true});
if (sent.submitted && message[0])
{
    commit(message);  // the app's own
    message[0] = 0;   // cleared behind the field, which takes the empty value in
}
```

**The scrolling is the core's.** A text area is a scroll container that takes the keyboard, with
one child sized to the whole content and the lines drawn into that child - so the wheel, the
thumbs, the clip and the offset's lifetime are the ones every scroll container has, and an
*unfocused* area still scrolls and still keeps where it was left. The one thing the component
does is put the caret back in view when it moves, through `set_scroll_offset`, and only then: the
wheel and the thumb are the person's, and an area that scrolled itself back every frame could not
be read past its caret. The core's tracks are drawn *over* the far edges of the content rather
than beside it, so the element keeps its own lines clear of them - a wrapped line breaks before
the vertical thumb, and an area whose lines run past its width is one thumb taller so that the
rows asked for stay whole.

**Text dropped into a field.** Every element that takes typing takes a text drag let go on it, and
**a drop is a paste at the drop point**: a text field and its presets, a text area, a combo field,
the tag input's entry, a color field's hex, the find strip's fields, the grid's cell editor, a
tree's rename - and the code editor's view and `code_field`. It is the editing element's own, so no
field declares anything for it. What is taken is `application::FORMAT_TEXT` - **UTF-8, by name**:
the bytes go into a UTF-8 buffer as they are, so text a drag calls `text/plain;charset=utf-16` is
not taken, and neither is text that names no charset at all. A source of text offers
`FORMAT_TEXT`.

**A field takes it from its border in**, as it takes a press. The target is the editing element,
which is a box inside the frame's padding, between the frame's decorations; the frame hands the
drag to it (`drop_onto`, above), so a text drag is the value's wherever in the frame it is held.
Over the padding above and below the line the text goes to the byte under the pointer's x, over
the leading padding to the start, and over a control at the trailing end - the clear mark, a
chevron - to the end, with nothing pressed: the release is the drag's. The tag input's frame says
the same of its entry. A frame whose value takes nothing takes nothing either - a read-only
field's, a number field's.

- *While the drag is held over it*, an insertion caret is drawn at the byte the text would go to -
  the byte under the pointer by the function a press goes through, so a password's bullets and a
  text area's lines are hit as a press hits them - **in place of the element's own caret**, which a
  field that has the keyboard would otherwise show beside it. The core's highlight is not drawn:
  the element is a box inside a frame, and a second box inside the field says nothing a caret does
  not. The **frame takes its focused look instead** - the `focus_ring` border it wears while its
  value has the keyboard - so which field the text is about to land in is said by the field.
- *At the drop* the caret goes to that point - the release's, whatever the pointer did in the
  events after it - and the text is inserted **through the command a paste runs**
  (`text::edit_command_t::paste_text`, which `paste` is once the clipboard has been read). So what
  a paste is, a drop is: a single line strips a line break, `maximum_length` lets in as much as
  there is room for, the field's filter is asked, and it is one undo step. **What is inserted ends
  at its first NUL**, as the clipboard's text does: a drag's bytes are not a C string, and a
  terminator a source counted into them by mistake would cut the field's value at the drop point.
  The edit happens in the
  frame of the drop, where the drag's bytes are, whether or not the element had the keyboard: it
  reports `changed` then, the keyboard arrives the frame after - as the pointer's, so no keyboard
  affordance lights - and `committed` comes when the edit ends, as any edit's does. Escape puts
  back the value the drop found.
- A drop on a **stand-in** - a `mixed` field's em dash - replaces the whole value, as the first
  keystroke there does: the byte under the pointer names nothing in a value the person never saw.
- It is taken **as a copy and nothing else**: a paste leaves its source alone, so a source that
  offers only a move is refused. `read_only` and disabled elements take nothing, and neither does a
  **number field** - a number dragged from somewhere is the person's to type. No element takes
  files unless it asks; a path field does (below).
- **A host does to a drop what it does to typing**, a drop being a change that arrives without the
  keyboard. The tag input commits a tag at every comma in what was dropped and keeps what follows
  the last in its entry; a color field's hex asks its filter, so text that is no hex goes nowhere
  though the slot said it takes text; a combo field's list opens on the drop, filtered to what
  went in, and is still there for the arrows once the keyboard has come; a grid's cell editor
  takes it into the edit that is open, and a payload carried across the sheet on its way there
  selects nothing and ends nothing.
- The code editor's view does the same on the editor its document always has: every caret of its
  own gives way to the one mark while the drag is held, and the drop leaves one caret after what
  went in. A drop on a section's rows inserts nothing - they are not lines of the buffer - and no
  caret is shown there.

A drag can begin with a field still focused only from something that leaves the keyboard where it
is (`no_blur`: a tree's row, a dock's tab); a press anywhere else is a press away from the field.

**Path fields.** A text field holding a path, with two more ways in: a file let go on it, and the
platform's dialog behind the folder at its trailing end. It is a preset over the text field like
`search_field`, not a second editor - what is typed, selected and undone in it is a text field's.

```cpp
char output[512] = "/renders/brick_wall.png";
ui::field_event_t event = ui::path_field(frame, "Bake to", output, sizeof(output),
                                         {.kind = ui::path_field_kind_t::save_file, .extensions = "png;jpg"});
```

- **`kind`** says what the path names and so which dialog Browse opens and what a drop must be:
  `open_file` (a file that exists), `folder`, `save_file` (a file that may not exist yet).
  `extensions` is `"png;jpg"` as `filesystem::path_has_extension` reads it - Browse's filter and
  the drop's check alike; null is any.
- **Two things are let go of here, and they say "here" differently.** The *frame* takes
  `application::FORMAT_FILES` holding **exactly one** local path that passes the check - the
  extensions for a file, being a directory for `folder` - decided by what the drag holds as the
  field declares, so the core's highlight is on the frame only under a file it would take, and the
  drop replaces the value whole (`changed` and `committed`, as a pick - and nothing at all when
  it is the path the field already holds, which is no edit). Several files are refused
  rather than the first being taken: a path field holds one. It takes the file as a copy or a
  link, whichever the source allows - the field reads where the file is and carries nothing out.
  The *value* inside takes dropped text like any field's, at the point it is let go on, with the
  caret and the frame's focused border; the frame's own target is asked first and what it does not
  take goes on to the value.
- **A path that does not fit the caller's array is not taken**, from a drop or from Browse: a path
  cut where the array ends names some other file.
- The `folder` check is one `filesystem::info` on each frame a drag of one path is in flight, for
  each such field declared - the only place a declaration here touches the disk.
- **Browse** opens the platform's dialog for the kind, with the extensions as its filter and the
  value as its starting path, and the answer replaces the value when it arrives (reporting
  nothing if it is the path already there) - some frames
  later, inside an iteration of application's loop. **The answer has two owners**, the dialog in flight and the
  field, and whichever lets go last frees it: a field that is gone when its dialog is answered -
  its panel closed, its context destroyed - is never written to and leaks nothing, and a dialog
  cancelled changes nothing. One dialog a field: the folder is disabled while one is open.
  (An *application* that shuts down with the dialog still open and the field gone never frees
  that answer, exactly as `filesystem` does not free its own half of an abandoned dialog.)
- `no_browse` leaves the folder off for a field that only takes typing and drops; `read_only`
  takes neither a drop nor Browse.

**Reference fields.** An asset slot - Unity's object field, Unreal's asset picker, Godot's
resource picker: a field whose value is the app's own id for a thing, a `uint64_t` with 0 meaning
none. **The field owns no data about what a value refers to; it asks.**

```cpp
static bool describe(void *user_data, uint64_t value, ui::reference_t *out);          // names a value; false = the app no longer knows it
static uint32_t candidate_count(void *user_data, const char *filter);                 // the picker: how many match what was typed ...
static uint64_t candidate(void *user_data, const char *filter, uint32_t index);       // ... and which is the index-th
static bool resolve(void *user_data, const char *format, const void *data, size_t size, uint64_t *value); // what a drag's bytes are

static const char *const formats[] = {"application/x-my-asset"};
ui::reference_field_options_t options = {.describe = describe, .candidate_count = candidate_count, .candidate = candidate,
                                         .formats = formats, .format_count = 1, .resolve = resolve, .user_data = &textures};
ui::reference_event_t event = ui::reference_field(frame, "Albedo", &material.albedo, options);
if (event.field.changed) { /* dropped, picked or cleared: one undo step */ }
if (event.located)       { /* a click on the value: reveal it in the browser */ }
if (event.opened)        { /* a double click: open the thing */ }
```

- **What it shows** is `describe`'s answer: the name, a `detail` after it in the muted color (a
  kind, a folder), and in the leading slot a `picture` - any paint, a thumbnail - or an icon, or
  the library's own stand-in. No value reads "None"; a value `describe` answers false for reads
  **missing**, in `error`, with whatever detail it was given - never a blank, since a slot that
  silently shows nothing for a deleted asset is how a broken reference ships. `mixed` is the em
  dash of a multi-selection whose references differ. The strings are copied where they are drawn,
  before the field next asks, so a `describe` that formats a name into one buffer of its own is
  enough.
- **The name is the last thing to give way**, in the field and in a row of its picker. The detail
  is the secondary word, so where the two do not fit together it goes first and it goes *whole* -
  it is drawn or it is not, never cut - then the room between them goes, and only then is the name
  cut at its end, down to a floor of three ems (a few letters and the mark) and no further. That
  floor is a minimum width as anything has one: a name shorter than it stands in a box that wide,
  so beside a two-letter name the detail goes a little sooner than the two words alone would ask.
  Nothing of it reaches the field - a field's width is its caller's - and a field narrower than
  its picture and the floor clips what is left, as it clips any value. A picker is never narrower
  than its own least width, where a row always has the room. (The two words are a collapsing row -
  `box_t::collapse`, the detail at the lowest priority, the name `never_collapse` - which is the
  whole of it, and what an app's own "name and detail" row would be written as.)
- **A drag over it** is decided by content. While a drag that offers one of `formats` is in
  flight the field calls `resolve` with the bytes it carries - in the first of the field's formats
  the drag offers, the order being the field's preference - and declares that it takes the drag
  only when `resolve` answers a value. So the core's highlight and the image's badge say yes or no
  before the pointer arrives, the release does what they said, and a texture slot stays dark
  under a sound. The **frame** is what takes the drop - the field takes a thing whole - so the
  highlight follows the frame's rounding. A drop sets the value and reports `dropped`, with
  `changed` and `committed`. **The value it already holds, let go on it, reports nothing**: it
  lights - it would hold it - and the source is told its link was taken, but nothing changed, and
  `committed` is where an app groups an undo step. (A `mixed` field is the exception: its values
  differ, and a drop or a pick sets them all.)
- **`resolve` is a lookup.** It is called from the field's declaration on *every frame* such a
  drag is in flight - for every such field declared, not only the one under the pointer, since
  what a field takes is said before the pointer arrives - and once more at the drop. One that
  parses the bytes and looks a value up costs nothing at that rate; one that opens a file to learn
  what it is hitches the frame for the length of the drag. Nothing is kept between frames on
  purpose: the verdict is about the app's state as well as the bytes.
- **It may answer differently at the drop** - the thing was deleted in the frame between. The
  field then changes nothing and reports nothing, and the drag's source has already been told the
  operation was taken, the core having decided the drop a frame's declarations ago. That is why a
  field's operation is a **link** by default (`operations` 0): a field refers to the thing and
  does not take it, and nothing is lost by a link that did not happen. An app that gives a field
  `DROP_MOVE` carries the move out on the field's own `dropped`, where it knows it happened - never
  in the source on `drop_operation` alone.
- **The picker** is for a person who would rather not drag: a popup under the field, opened from
  the picture - the door rule, the picture being what a person aims at - and from Enter, Space
  and Alt+Down while the field has the keyboard. It **takes** the keyboard: a search field at its
  top holds it for as long as the picker is open, what is typed there reaches `candidate_count`
  and `candidate` as the filter, the arrows walk the rows, Enter takes the one they are on, a
  press takes the one it is on, and Escape closes it with the value untouched - and every way out
  hands the keyboard back to the field. "None" is the first row unless `no_clear`, and the value
  the field holds is marked. **The app is pulled a screenful at a time**: the list asks
  `candidate` for the rows its window shows and no others - on its first frame too - so a project
  of ten thousand textures costs a screenful. It opens with its search empty, its cursor on the
  first candidate and its list at the top, whatever the last visit left; typing puts the cursor
  back on the first candidate of what is left. Both callbacks null is a field with no picker, and
  its picture is then no door. **A value does not move because its door is locked**: read-only,
  disabled or with nothing to pick from, the picture keeps the room it has as a door, so the names
  in a column of slots begin at one place whichever of them may be changed.
- **The keyboard**: the field is one tab stop. Enter, Space and Alt+Down open the picker; Delete
  and Backspace clear, as the x at the trailing end does (`cleared`). `no_clear` is a reference
  that must always be set: no x, no "None" row, and Delete does nothing.
- **`located` and `opened`** are a click and a double click on the value, where there is a thing
  to show; neither changes anything, and the second press of a double click does not ask again
  where the thing is. `read_only` shows, locates and opens, and is changed by nothing - no drop,
  no picker, no clear; `disabled` dims and takes nothing at all.
- `field.activated` is the field taking the keyboard *or* opening its picker, `deactivated` its
  having neither - each said once, however the picker came and went.

The gallery's **Reference fields** entry is a small material - two texture slots, a sound, a name
and an output path - beside chips that carry an asset's id, its file and a note, so each field can
be watched taking what it should and refusing what it should not.

**Numbers.** A number field is two halves of one control: idle it is a surface that scrubs, and a
press that never moved is a click that hands it to the editor with the value selected.

```cpp
float32_t exposure = 1.5f;
ui::number_field(frame, "Exposure", &exposure, {.step = 0.1, .unit = "EV"});
ui::number_field(frame, "Samples", &samples, {.minimum = 1.0, .maximum = 4096.0, .steppers = true});
ui::vector_field(frame, "Position", &position, {.step = 0.1});          // X Y Z as one shape
ui::slider(frame, "Volume", &volume, {.minimum = 0.0, .maximum = 1.0, .step = 0.01, .show_value = true});
ui::range_slider(frame, "Exposure", &low, &high, {.minimum = -4.0, .maximum = 4.0, .step = 0.25});
```

The scrub is the core's `drag` with `relative_pointer`: the pointer is grabbed, hidden and put
back where it was pressed, so it can travel as far as the value needs. The value is a **pure
function of the total travel** since the press - `item_t::drag_total`, which counts from the press
and not from the threshold - so backing off a clamp releases it instead of winding up. Shift makes
a step cost ten times the travel and control a tenth: what changes is the travel, never the step,
so a whole-number field stays whole however slowly it is dragged. The modifiers are
`modifiers(builder)`, what this frame's resolve saw, so a headless run drives them like everything
else.

`step` and `decimals` are one rule: `step = 0.25` writes two places because that is what writing
it exactly needs, and `step = 1` is how a floating point field shows none. What is typed is
settled - made whole, then clamped - on every keystroke that changed the text, so the number the
caller holds is always one this field would accept.

**What a typed number is while it is typed.** The text is the person's until the keyboard leaves.
Taking the keyboard changes nothing by itself - a field showing 1.23456789 to three places leaves it
1.23456789 - and the value follows every key that reads as a number, settled by the field's bounds:
"300" in a field bounded at 255 is 255, and goes on reading "300" while it is typed. Where the app
keeps another number than the field wrote - a narrower type (a float32, an int), a percent of a
fraction it stores, its own clamp or snap, a refusal - the text stays as typed and reads what the
app kept when the keyboard leaves, and `changed` is said of the number the caller holds. A value
set from elsewhere - a Reset button, a stepper, a scrub in another view - is followed, typing or
not, and is what Escape goes back to from then on; otherwise Escape puts back the number the
keyboard found: the number, not the places the field shows of it.

That is the fields' one rule for **a value that is not text, typed as text** (`_typed_value`, the
function a color's hex slot is on too), and the number field's editor half is a caller of it. The
part that is a number's own is how the field knows its own write when it comes back: seldom as the
bytes it left. A float32 behind the field keeps the nearest float32, an int its clamp, and
`percent = fraction * 100.0` with `fraction = (float32_t)(percent / 100.0)` - the commonest line a
property row has - hands back 0.99999997765 for a typed 1. So **the frame after the field wrote
the value, the number handed in is that write as its caller holds it**: taken for the field's own,
not printed, and not what Escape goes back to. Read as somebody else's - which is what it once
was - the field printed its own number over the typing on every key: "0.15" could not
be typed into a float32 field or a vector field, "12.5" into a percent of a fraction came out 1.0,
and `changed` was said on every frame the field kept the keyboard. The cost is one frame: a value
set from elsewhere in the very frame after a key the field took is read as what the app made of
that key.

A **vector field** is two to four number fields as one shape, each with its axis color down its
edge, and `uniform` locks them together by ratio (by the same amount instead when the one being
edited started at zero, where a ratio says nothing). A **slider** has nowhere to scrub to: the
handle is wherever the pointer is, so pressing the track jumps it there and pressing the handle
picks it up where it was grabbed; the arrows and Home / End move it too, and `show_value` puts an
ordinary number field on the end. A **range slider** is one track with two handles that stop
against each other.

**A run of controls drawn as one shape** is `begin_input_group` / `end_input_group`, and it is a
`joined` box: the run carries the outline and the rounding and clips the whole of it to that
shape, and a control that sees `scope(builder).joined` squares its corners and leaves the outline
to it. The seam is the row's own gap showing through. Nothing counts members and nothing waits a
frame for the count - which is what the imgui version had to do - so a run is right the first
frame it is drawn.

**The pickers: a combo field and a color picker.** A picker is a field frame, the editing element
inside it, and a floating layer behind its chevron - and the layer **never takes the keyboard**
(`layer_focus_t::leave`), so the field is still being typed into while its list narrows:

```cpp
ui::combo_field(frame, "Material", text, sizeof(text), items, count);
ui::color_field(frame, "Tint", &tint, {.swatches = palette, .swatch_count = 12});
ui::color_picker(frame, "##picker", &tint, {.alpha = true});   // the same picker, in place
```

The chords a picker owns - Up and Down, and Escape while the list is open - are declared on the
editing element as `reserved` and handed straight back in `unhandled`, rather than taken away from
the editor: in a single-line editor the vertical arrows *are* Home and End, so a combo field that
did not reserve them would move the caret instead of walking its list. That replaces the imgui
version's `SetKeyOwner` fights and the two repairs `NoFocusOnAppearing` forced (raising the popup
to the display front, dismissing it by hand because imgui's click-outside rule ran through
`FocusWindow`). Escape closes the list without touching the text; a second one is then the editing
element's own revert, because with no list in the way the element declares it again.

A color field opens its picker from the **swatch**, and carries no chevron at all. The swatch is
not the little square it draws - it is a zone the frame's full height, starting at the frame's own
edge (the frame gives up its leading padding to it) and lighting up under the pointer, because the
color is the thing a person points at to change a color. A chevron beside it would be a second
door into the same layer, and it would take width from the one field whose value - a hash and eight
hex digits - has the least to spare; every color control outside this library is a swatch and its
value for the same reason. Its highlight is a wash of `text` rather than `surface_hovered`: the
frame *itself* turns that token when the pointer is anywhere in it, so a zone painted the same
color would disappear exactly when someone is pointing at it. `no_popup` leaves the swatch a plain
sample that opens nothing - in the room it has as a door, so the value beside it stands where every
other color field's does: a value does not move because its door is locked, which is the reference
field's rule and one function with it (`_leading_picture`). **`mixed`** is the other fields' - an em dash in the hex slot, or in every
channel of the run, until the first edit replaces the whole value - and a swatch that **claims no
color**: its frame and nothing in it, since black would state a color and the checkerboard a
transparent one. A gradient editor with no stop selected shows its stop's color field that way.

That zone is the **leading slot** of the shared anatomy, and the date and time fields stand in it
too: a date field's door is a calendar glyph and a time field's is a clock, each of them the whole
left end of the frame and neither of them beside a chevron. The rule the three share is that the
door is a picture of what is being chosen, at the end of the field the eye is already at - and that
a mark which opens nothing is not drawn at all, so a `no_calendar` date field and a time field with
no `list` behind it carry no glyph and keep the width. An app that wants a picture there anyway says
so with `leading_set` / `leading_icon`, which is the door's face when there is a layer and a plain
decoration when there is not.

`model` shapes the field as well as the picker's row. `hex` is one text slot - the compact form, the
paste target, and what a narrow row asks for. Any other model draws the **picker's own channel run**
in the field, with the swatch as its first segment: `joined` is what makes the two one control,
squaring the segments' corners and leaving the outline to the run, and it is the same
`_picker_channels` call the layer makes, so a channel is scrubbed and typed in the field exactly as
it is in the popup. Which shape a field takes is the **caller's** choice and never a measurement of
its width: a control that switched its interaction model from its own solved size would be a frame
late and could oscillate - narrow enough for text, which is narrower, which fits, which is too wide.
The caller knows whether it is a property row or an inspector panel and the field cannot.

**The hex slot is a value that is not text, typed as text**, and it follows the one rule every such
field has (`_typed_value`, in the fields' shared anatomy; the field's slot and the picker's own hex
row are one function over it). The text is the person's while the slot has the keyboard and nobody
else moved the color: a text that is no color yet is kept as typed and changes nothing, and every
text that reads as a color is that color at once - `#ff0` on the way to `#ff0000` is yellow for a
keystroke, as a number field is 1 on the way to 15. The text is printed from the color where the
slot has no keyboard, or the color is not the one the slot last left: a color set from anywhere
else - the app, the picker's square dragged under a focused hex - is followed, typing or not. The
color is written only where the text **changed**, so taking the keyboard changes nothing by itself.
And Escape puts back the color the keyboard found, or the one somebody else last set - the color
to the bit and not its eight-bit printing - reporting `changed` where that is another than the slot
held. The text lives in the store under the value element's own id. It used to be a stack array
re-made from the color every frame, which the editing element reads as the caller changing the
value behind it whenever the text is not the color's canonical printing: nothing half-typed lived a
frame, a character could not be deleted, a short form was written out long under the typing, and
Escape put back a text for one frame and no color at all. Only a paste, or one digit typed over
another, ever changed a color.

A channel run stands on the picker's own rule for the person's place (below), and on the same
place as the picker in the field's layer: the two are one control, and a color typed down to black
in the run is the same black to the picker that then opens - hue, saturation and all. `changed` is
the color's, whichever half moved it; a place that moved under a color that did not says nothing.
For a `mixed` field a hex or a channel typed, or a color picked, is the edit whatever the bytes say,
the color held there being a stand-in for several. And the field's event is whole in either shape:
a channel run says `committed`, `cancelled`, `activated` and `deactivated` as its channels say them -
an undo step taken from `committed` is there for a channel typed as for a hex.

**`color_picker` is the whole picker**, and a component of its own for the same reason `calendar`
is: `color_field` opens it in a layer and a tool with the room puts it in a panel. It is a
saturation / value square over a hue strip, an alpha strip over its checkerboard, the color it was
opened on beside the color it is now, a channel row in `hex`, `rgb`, `hsl` or `hsv`, and an
optional palette the app supplies. The square and the strips are drags: a press puts the cursor
under the pointer and the pointer keeps driving it past the edges. Nothing here needs a texture or
a shader - a hue ramp is six two-stop gradients and the square is the hue under a white-to-clear
wash under a clear-to-black one.

The one thing worth knowing about its state: **what a color says is taken from it; what it cannot
say is the person's, and is kept.** A place in a picker is four numbers - a hue, HSV's saturation
and value, the saturation an hsl row shows - and a color is three, so some colors leave part of
the place unsaid: a grey has no hue, black neither saturation, white not HSL's. There the strip's
handle, the square's column and a row's numbers stay where the person put them, through black,
through white and through a grey, in the hsl row as in the hsv one - and **by whichever door the
color went there**: a row typed, the square, the palette, the swatch that puts the color back, the
caller. The caller's too, because "set from elsewhere" cannot be told from "set by the other half
of this control", and a grey says no more of a hue whoever set it; so a grey or a black an app sets
shows the hue the picker had, where the handle once jumped to red. The tests are exact and the
conversions' own, the questions `color_to_hsv` and `color_to_hsl` answer with a 0: a color a hair
off grey says a hue and is taken at its word. A color first seen is taken whole.

Two consequences. **What a color does say is where the marks stand**: an app that keeps its color
in eight bits hands back the color the picker's own hash already calls the same, and nothing moves;
one that rounds coarser hands back another color, and the handle and the cursor stand on that
color's place - which is where they sit, not a drift: with no input nothing moves and nothing is
written. And **the picker's `true` is the color's**: a hue moved at a grey, a saturation typed at
black, move the place and leave the color, and are not a change - an undo step for a color that
did not change is what `changed` must never be.

`color_from_hsl` / `color_to_hsl` joined `color_from_hsv` / `color_to_hsv` in the core for the
channel row - the same cone read from the other end, and how CSS writes a color down.

**Dates and times.** A `date_time_t` is edited **segment by segment** - a digit fills the part the
caret is in and hands it on when the part can hold no more, the arrows step that part and wrap
inside it, Home and End go to the ends, and Delete clears the date the caret is in:

```cpp
ui::date_field(frame, "Due", &due, {.today_button = true, .clear_button = true});
ui::time_field(frame, "Reminder", &at, {.hour12 = true, .step = 15, .list = true});
ui::date_range_field(frame, "Period", &from, &to, {.presets = presets, .preset_count = 4});
ui::datetime_field(frame, "Starts", &at, {.hour12 = true, .today_button = true});
ui::calendar(frame, "##calendar", &day, {.week_numbers = true, .adjacent_days = true});
```

A calendar's "today" - its marker, its footer button and the page an empty value opens on - is the
clock's unless `calendar_options_t::today` pins one, which is what a tool showing a simulated date
wants and what a golden image needs: a picture that depends on the day it is run is not a test. The four
date and time fields carry the same `today`, forwarded to their pickers and to the day an empty value's
arrows start from.

The run is **one focusable item holding a row of segment items**: the run carries the keyboard, the
OS text input session and every chord, and the segments carry the presses. Because a segment is an
ordinary item and two items that do not overlap are both usable, a press lands on the part it lands
on - where the imgui version had to answer every press geometrically, hold imgui's active id and
pay back the two things that cost. A segment asks for `no_blur`, so a press on one is not a press
away from the field; the whole run is one stop in the tab order, so Tab leaves the field. **Alt +
arrow opens and closes the picker**, which is what lets the plain arrows step a segment without ever
fighting the picker for the key.

A **range** is two dates in one run, and that is the one shape the frame's leading slot cannot mark:
one door at the frame's edge stands before the first date and nowhere near the second. So a range
field's marks are segments of the run itself - a calendar before each end, both of them doors into
the one picker - which is the shape the color field already has in its channel form, where the
swatch is a segment of the run rather than a zone beside it. `_segment_kind_t::glyph` is that
segment: drawn and pressed, never focused, and skipped by the caret exactly as a separator is.

The `calendar` is four views over one grid - days, months, years, decades. The header button goes up
a level and a cell comes back down, so any month of any century is three presses away and `<` `>`
are never the only way to travel. The grid is a **wrapping row**: seven cells to a line, eight with
an ISO week number, twelve zoomed-out cells three to a line. There are no row boxes and no cell
positions - the solver breaks the lines, which is the whole of what the port removed here. Nothing
in it asks for `no_blur`: a press inside a floating layer never blurs, so pressing a month button or
the start of a range leaves the keyboard in the field and the picker up.

A day picked keeps the **time of day**, which is what lets `datetime_field` put a date field and a
time field over one value in one input group: the date half writes the date and leaves the clock,
the time half the other way round. A range field is one run of segments over *two* dates with the
separator between, so the caret walks from the start's last part to the end's first with nothing to
special-case, and each end holds the other as a limit - a typed value cannot cross over any more
than a picked one can. Picking runs start-then-end, and the grid previews the span to whatever day
is hovered until the second press lands.

**Popups, menus and dropdowns.** A popup is a floating layer and nothing else:

```cpp
if (ui::button(frame, "File")) { ui::open_popup(frame, "file menu"); }
if (ui::begin_popup(frame, "file menu"))
{
    ui::menu_item(frame, set, icon, "New", "Cmd N");
    ui::menu_item(frame, "Import", "Cmd I");   // no icon: the gutter is still reserved
    ui::menu_separator(frame, "View");         // a titled group heading, rule beside it
    ui::menu_item(frame, "Word wrap", nullptr, wrap); // a check in the gutter
    ui::end_popup(frame);
}
ui::dropdown(frame, "Projection", names, count, &selected);
```

`open_popup` records the element it follows as the anchor - by `element_id`, the id that element
is *known* by, so a control whose outermost box happens to be anonymous still anchors its own
menu - and opens a `menu`-kind layer. Everything after that is the core's: the solve places the
layer against the anchor's rectangle **of this frame** by the rule `floating_options_t`
documents, flipping side and alignment independently as the room runs out and capping the layer
to the roomier side when neither fits (so a long menu scrolls rather than running off the
display); the resolve closes it on a press outside it or on Escape, closes its children with it,
and - because it is a `menu` kind - gives it the keyboard so the arrows walk its rows. The
component contributes the box: a raised, outlined, rounded, scrolling sheet.

**A menu is compact.** Every `menu`-kind sheet is the small control size outright
(`theme_t::control_height_small`), wherever it is declared: a popup or a context menu of the `menu` kind, a
dropdown's and a combo field's list, a time field's list, a toolbar's and the dock's overflow, the code editor's list
of actions. Its rows, its separators and anything else put in it read that size from the sheet's scope, so a menu
opened from a regular toolbar is as dense as one opened from a compact bar, and no caller pushes a size around a
menu. A `panel`-kind sheet is ordinary content and keeps the control size of the place it is declared. A theme opts
into **large menus** with `theme_t::large_menus` (the theme file's `large_menus`): a menu then takes the control size
of its place as a panel does - the full control row where nothing smaller is pushed. It is a look decision for a
whole interface, as `tooltip_arrow` is, so it is the theme's rather than a call's.

A menu row is a `fit` column's stretched child, which is "size by content, hit the full row" said
once - imgui had no way to say those two things at once, so the imgui version split `ItemSize`
from `ItemAdd` by hand. It is a **tab stop only in a layer that took the keyboard**, since that is
what the arrows walk; the rows of a list that left the keyboard in the field being typed into are
not, or a press on one would take it from the field. Every row reserves the same leading gutter
whether or not it fills one, which is what puts a mixed menu's labels in a single column, and
choosing a row closes the popup it is a row of. A row that *opens* something (a picker, a submenu) is therefore an ordinary
control in a `panel`-kind popup rather than a `menu_item`. A row that **toggles** says `keep_open` (`menu_item_options_t`): chosen - a press, or
Enter on it - it answers true and leaves its menu open, so a set of them is ticked on and off in one visit, a filter's;
its check is the caller's `selected`, flipped where it answers. Escape, a press outside or a plain row close the menu
as ever. The rules are drawn in `border`, never
`divider`: `divider` is every preset's `background_recessed` value so that a splitter melts into
the chrome strips, and a menu's rule is drawn on `background_raised` - seven values off white on
the light presets, which is no rule at all.

`begin_context_menu` opens at the pointer on a right-click of the previous **item** - an item,
because "was this right-clicked" is an item's report and nothing else in the core answers it, so
a region that wants a context menu is declared with `item(...)` and `POINTER_BUTTON_RIGHT` among
its buttons. `dropdown` is a field frame with a chevron and a list behind it, never narrower than
the control; `begin_dropdown` / `end_dropdown` is the same control with the rows left to the
caller.

**Panes and splits.** A pane is a scroll container; a split pane is a row (or column) of two of
them with a divider item between:

```cpp
const ui::pane_options_t workspace = {.split = ui::split_axis_t::columns, .size = &sidebar};
ui::begin_pane(frame, "workspace", workspace);
  /* the sidebar */
ui::split_next(frame, workspace);
  const ui::pane_options_t editor = {.split = ui::split_axis_t::rows, .size = &log, .track_second = true};
  ui::begin_pane(frame, "editor", editor);
    /* the editor */
  ui::split_next(frame, editor);
    /* the log */
  ui::end_pane(frame);
ui::end_pane(frame);
```

`split_next` is **handed the options again**, because it is where the second region is declared and
everything that region is laid out with has to be this frame's: its floor, and under
`track_second` the size itself, which a drag this frame has already moved. It decides the size
through the same function `begin_pane` does. Read back from what `begin_pane` recorded instead,
both were a frame old - the store applies a write at `end` - and the size's frame was the one that
showed: a right sidebar at half the window on the frame its pane first appeared, which is the frame
an image canvas fits its picture on, and a frame behind its divider while it was dragged.

The **clamping is the solver's**. The two regions are grow children with weights and floors: a
child starts at its minimum and one that reaches its maximum drops out with the rest
redistributed, so the sized region takes the size it asked for while there is room for it and
gives way to the other's minimum when there is not - which is the imgui version's two clamps said
once, with no extent measured and read back to work them out. `proportional` is a `percent` of the
shell, which the solve resolves exactly. An unset size resolves to those equal weights and is
written back on the frame that can say what half came to, so an app never has to special-case "not
decided yet"; the window resizing never rewrites it, and what was asked for comes back when the
room does.

The divider's drag is **absolute travel from the press**, never a sum of clamped deltas - backing
off a clamp releases it instead of winding up, the rule a number scrub and a table column follow.
It is answered by the *next* `begin_pane`, which is the frame the regions are laid out with it, so
the anchor is the only thing a pane keeps besides the size. The band is filled whole in
`divider`: a hairline centred in it would show the page either side, which reads as extra borders
wherever it crosses a recessed strip. **It is grabbed wider than it is drawn**: the band
is `divider_width`, three points, and the item that takes the press reaches `DIVIDER_GRAB_WIDTH`
(eight) across it through `item_options_t::hit_outset` - a scrollbar track's rule with the pane as
the container, so the zone lies over both regions and what they hold although the second is
declared after it, and the resize cursor shows over the whole of it.

**An item can be less than its rectangle, too**: `item_options_t::hit_polygon` is
a closed polygon in the item's own points from its rectangle's corner - a decision's diamond, a
document's wavy foot - and the item is hot and takes the press only inside it, by an even-odd test,
so a concave one is right. Outside it, in its rectangle's empty corners, the point falls to whatever
lies under it: the canvas round a shaped node, where a marquee begins, or a wire drawn there. It is
geometric like the rest of the hit: copied at declaration as `keys` are, read from the frame before,
scaled by the element's scale as an outset is, so a zoom and a transform root take it with them.
**What lies under the point is still the rectangle** - the wheel, a drop and pick mode walk out from
the element there, as for an outset. Fewer than three points is the rectangle
(`degenerate_polygon`); a polygon and an outset do not combine - one says the item is less than its
box and the other more - so the polygon wins and the frame says so (`hit_polygon_with_outset`).

**Chrome: the titlebar, the toolbars, the actionbar and the statusbar.** Each strip is a band in
`background_recessed` (a toolbar in `toolbar_background`) with a `chrome_border` rule along its
content-facing edge and a padded run of ordinary components inside it:

```cpp
ui::begin_titlebar(frame);
ui::text(frame, "pyco base");
ui::titlebar_right(frame);                    // what follows is against the far edge
ui::icon_button(frame, set, close, "##close", {.kind = ui::button_kind_t::ghost});
ui::end_titlebar(frame);

ui::begin_toolbar(frame, ui::toolbar_variant_t::compact);
ui::toolbar_items(frame, commands, count, &clicked);   // folds into a "..." when narrow
ui::toolbar_right(frame);
ui::begin_toolbar_group(frame);               // a joined cluster
ui::toolbar_toggle(frame, {.label = "Grid", .set = &set, .icon = grid}, &grid_on);
ui::end_toolbar_group(frame);
ui::end_toolbar(frame);
```

Three pieces of the imgui version disappear here.

A **trailing group** is a growing `spacer`. `titlebar_right`, `toolbar_right`, `actionbar_bottom`
and `statusbar_right` are one call each and nothing else: the solver packs what follows against
the far edge, so nothing is measured from last frame, nothing is held back from the leading
content by a clip, and a strip that first appears is right on its first frame.

The **overflow** is the solver's collapsing row. `toolbar_items` declares its commands in a
`collapse` row, the solve hides what does not fit (the last declared first), and the component
reads that back next frame through `element_result(...).hidden` to fill the "..." menu. The "..."
is `never_collapse` and is declared only once something *has* been hidden, so a bar that fits
carries none - and the two states cannot oscillate, because "something is hidden" is exactly what
keeps it there. A collapsing container's **floor** is what is left when everything that may
collapse has, so the row really does give way before the trailing group beside it is squeezed.

A **toolbar group** is `box_t::joined` and nothing else: the members square their own corners and
leave the outline and the rounding to the run, exactly as a split button's halves do. Nothing
counts the members and nothing waits a frame for the count.

The **compact bar's inset is one number**: a plate is held a few points off the band above and
below, and the strip's two ends take the same, so the first and last controls sit inside it
exactly as their neighbours do. A rule between two groups is centred by its row like everything
else on the bar - `toolbar_items` says so, because the controls in it are `grow` and fill the row
either way while a separator is a short fixed rule that would otherwise hang from the top edge.

Two numbers travel by the scope rather than in a variable. A compact bar **is** a bar of small
controls, so `scope_t::control_size` is what a control on it reads to know which variant it is
drawing for; and a rail's glyph size is the scope's font size, so widening the rail really is
what scales its icons. A rail item is a square the rail's full width, and the width is the app's -
so the height is a `measure`: the solve asks the item's leaf for a height at the width it
produced and is handed that width back. No state between begin and end, and no frame of lag.

An **actionbar item may show letters in its figure's place** - a rail of spaces naming each by its
initials, "TP" for "this project". The same item: its square, its states, its badge, its marker and its tooltip; the
letters in the figure's color by the figure's rule (`icon_color`, or the bar's own) and at the figure's size, made
smaller only where wider than 1.8 figures - a look, sized as the figure is, which at the default rail is inside the
square ("WM", the widest pair, at about 96%). Meant for one or two letters; a longer text is drawn smaller to stay
whole, up to `MAXIMUM_ACTIONBAR_LETTERS_BYTES`. The app gives the letters - pyco base never makes them from a name:

```cpp
ui::actionbar_item(frame, "TP", "This project", shown == project, {.icon_color = project_color});
```

What stands in the figure's place **may sit on a tile** (`actionbar_item_options_t::tile`): a rounded
square a little larger than the figure, in the mark's color by the same rule, the figure or the letters drawn smaller
inside it. A tile gives a rail of places the icons' footprint, its color as an area rather than a line, and its letters
a quieter second cue. `tinted` fills the square with the color at a low alpha, deeper when the item is selected or under
the pointer; `solid` fills it with the color and draws the mark black or white by the color's luminance; `outlined`
draws its edge in the color at the figure's line weight. `none`, the default, is the mark alone. Every length is a
fraction of the tile's side, and the side one of the figure's size, so a wider rail scales the tile as it scales the
figure:

```cpp
ui::actionbar_item(frame, "TP", "This project", shown == project, {.icon_color = project_color, .tile = ui::actionbar_tile_t::tinted});
```

**The window drag** is the core's. A strip is declared with `box_t::window_drag` - which
`begin_titlebar` does, and a dockspace under `titlebar` for the bars along its top edge - and
`ui::titlebar_drag_at(context, x, y)` answers the window's hit test with **the core's own hit
test**, walked over the frame the next resolve reads: a point of a strip is the
window's unless something drawn over the strip takes a press there - an item inside it or
declared after it, a scrollbar, a divider's grab zone (`item_options_t::hit_outset`), a layer by
its rectangle or a modal by its dimmed page. An item **under** the strip takes nothing there - an
ancestor, a container item round a titlebar, or one declared before it - and a disabled item or a
box takes no press anywhere. So the window's hit test and the core's never say two things of one
point: a popup open over a bar is a popup to both, its padding included, and so is one on its way
in, whose rows are drawn through a transform. Until then the strip was a rectangle copied at `end`
less its own items' rectangles, which a popup's padding, a popup declared from outside the strip,
the inspector's panel and a modal all went through. It must be geometry only and it must latch its
press-time answer, both for reasons that are facts about AppKit and SDL rather than about imgui.

**Modals and dialogs.** A modal is a `modal`-kind layer, and the kind carries most of it: the
core blocks hit testing beneath it, dims the page with `shadow`, gives the keyboard to its first
tab stop, traps Tab inside it, and never closes it by itself - a dialog asks a question, and
dismissing it *is* an answer.

```cpp
if (ui::button(frame, "Discard...")) { ui::open_modal(frame, "discard"); }
ui::dialog_result_t answer = ui::confirm_dialog(frame, "discard",
    {.title = "Discard changes?", .message = "...", .accept_label = "Discard",
     .accept_kind = ui::button_kind_t::danger});

if (ui::begin_modal(frame, "export", {.title = "Export"}))   // the open-ended form
{
    ui::dropdown(frame, "Format", formats, count, &selected);
    ui::dialog_result_t result = ui::dialog_buttons(frame, "Export", "Cancel");
    ui::end_modal(frame);
}
```

A modal is **named in the frame, not in the tree**. Every other id in the core is the hash of a
path, because everything else an id names sits somewhere: a control is where it is declared, and a
popup is anchored to the control it was opened after, so `open_popup` and `begin_popup` are
written side by side and the path is what tells two rows of a list apart. A modal sits nowhere -
its root is the window - and its two calls are never side by side: the button is in a row, a
toolbar or a menu, and the dialog is declared at the end of the function, outside all of them, as
in the snippet above. Under a path-relative name that ordinary shape opens a layer under one id
and declares it under another, and the core closes it for want of anyone declaring it: a button
that does nothing, silently. `open_modal`, `is_modal_open` and `begin_modal` therefore hash the
name against a namespace of their own, so two components that choose one name share one dialog -
a `duplicate_id` the moment both are open, which is the right way round.

**A bare sheet** (`modal_t::bare`) is the frame alone, for a pane that is a small window of its
own - a finder, a picker with a preview - where a dialog is copy on a sheet. It keeps no padding
but its border's own width, so a band declared in it reaches its edges and never covers the
border; no gap between what is declared in it; the window's `background` for its fill, where a
dialog's is `background_raised`, so what is laid out in it reads as the window does; and it draws
no `title`. **Its edge is the chrome's**: `chrome_border` in a theme that draws its chrome's edges;
in a theme whose chrome is flush - One Dark, the dark presets - `border` at about a third of its
strength, a quiet line that still parts the sheet from the dimmed page, where a dialog's edge is
`border` whole. It clips at its rectangle, as every box does: a filled child standing in one of its
corners rounds that corner itself, by `theme_t::corner_radius_large` (0: `corner_radius`) less
the border. Everything else is the modal's as it was - the dimmed page, Escape, the keyboard
held in it.

The layer's **root is the window**, not the sheet, and three things fall out of that - each of
them hand-work in the imgui version. The sheet is centred with plain alignment rather than by a
placement rule; its maximum height is written down (the window less a margin) instead of being a
cap the placement discovers; and the dimmed page behind it is an item, so `dismiss_on_backdrop`
is an ordinary press rather than "the pointer is not over the window imgui thinks is hovered".

Escape and Enter are declared on the sheet, **and only while nothing is open on top of it**
(`is_innermost_layer`). A chord declared on an item is routed before the core dismisses a layer,
and the routing walks *out* of the layer the focused element is in - so a dialog that declared
Escape unconditionally would cancel itself when a menu opened inside it was dismissed. That one
question replaces `_modal_owns_keys`, the dismissed flag in the modal window's imgui storage, and
the `OpenPopupStack` / `BeginPopupStack` arithmetic behind both. Modals nest with nothing declared
for it: the inner one is opened later, so it is the innermost, and it takes the keys until it
closes. Each brings its own dimmed page, so `dismiss_on_backdrop` cancels one dialog per press,
innermost first - a press over the dialog underneath lands on the page of the one on top of it.

**A modal holds the keys as it holds the pointer**. A chord's walk goes out from the
focused item through `parent`, and a floating root's parent is the element that declared it - so
from a dialog's button the walk once went on into everything behind the dialog: an app's global
accelerators, a Save behind a "Save changes?" sheet. The walk now ends at the first root on its
way of a layer that holds back what is beneath it - a modal, the one rule the hit test reads too
(`_layer_blocks_beneath`) - so inside the dialog it is as it was (a list in it takes Escape before
the dialog does), and nothing behind hears a key while it is open: not the declarer's chords, not
a nested modal's parent's. An item that holds the keyboard beneath the topmost modal - an app's
own `focus` puts it anywhere - is routed as with nothing focused, so neither its chords nor its
Enter act behind the dialog, and a hot item beneath it - the pointer resting where it was as the
dialog opened - hears no hot key. A menu or a popup holds nothing back: a menu takes the keyboard
and blocks nothing, and a chord from inside either still reaches its declarer. A key in the frame
that first declares a modal is judged against the frame before, which had none.

Enter on a *focused* button activates that button - a focused item answers an activation key
before an ancestor's chord is looked at - which is why the primary action takes the keyboard as
the dialog appears: `dialog_buttons` asks for it on the frame the row first exists, before the
core's own "give a modal's first tab stop the keyboard" lands. A dialog whose content should have
the keyboard instead asks for it *after* that row, since the last focus request of a frame is the
one that lands; `prompt_dialog` does exactly that for its field.

**Tooltips.** A tooltip is a `tooltip`-kind layer anchored to the element before it - never hit,
never focused, closed by the core the moment nobody declares it again. An element a component declares inside its own
solve, known to the app only by its id - a code gutter's zone, `code_gutter_id` - takes one by that id:
`begin_tooltip_anchored(frame, id)` / `tooltip_anchored(frame, id, text)`. The same dwell, layer and placement; nothing
for an id the last solve did not hold. A press puts a tooltip away until a call sees the pointer off its anchor, and the
dwell moves only when it is asked: a caller that asks only the anchor under the pointer asks the one it asked last as
well, once the pointer has left it, or a pressed anchor's tooltip stays away for as long as the element is declared.

```cpp
ui::icon_button(frame, set, index, "##save", {.tooltip = "Save the document"});
ui::button(frame, "Publish");
ui::tooltip(frame, "Upload the build");   // on the element before it
if (ui::begin_tooltip(frame))             // more than a line
{
    ui::text(frame, "Find in files");
    ui::text_muted(frame, "Shift Cmd F");
    ui::end_tooltip(frame);
}
```

The sheet is centred under its anchor and flips above when there is no room, which is the
placement rule every floating root follows - so a row of toolbar buttons gets a row of tooltips
that line up, which mouse-following tooltips never do. **A press puts it away until the pointer
leaves** - a press of any button the anchor takes, or Enter or Space activating it - so a
button whose click opened something does not bring its tooltip back over it; the next arrival
waits the delay again. The game family's tooltip waits on the same dwell. It caps its width at a readable measure
(22 em, or `tooltip_options_t::maximum_width` points where a caller names one: a card shown both as a popup and on a
rest, as wide either way) and wraps there rather than at the window's edge: `tooltip()`'s text wraps
`word_then_character`, so a path or an address wider than the sheet breaks inside it - a
tooltip is where a name cut short elsewhere is read whole. In the open-ended form the sheet's
width reaches every fit child, and **a child wraps only where it asks**: a text
there that may run long says `.wrap = word_then_character`, and one that says nothing keeps its
width and draws past the sheet.

`theme_t::tooltip_arrow` (points, 0 = none in every preset) draws a pointer at the anchor. It is
the **core** that draws it, through `floating_options_t::arrow`, because only the solve knows the
two things it needs: which side the placement resolved to after a flip, and where the anchor's
middle fell along that edge once the sheet was clamped into the window - which is not the sheet's
middle whenever the sheet is against an edge. The gap is widened to hold it, its fill is the
sheet's own (its base pushed inside far enough to cover the sheet's border where it would
otherwise run across the arrow's mouth) and its two showing edges are stroked in the sheet's
border, so it reads on the light presets where that outline is the only thing separating a
floating sheet from the page.

`tooltip_options_t::side` moves that preference to another edge - the flip still applies, so a
tooltip near the window's edge still lands on screen. What it is for is a control on a strip down
an edge: an actionbar rail places its items' tooltips to the `right`, because below would put the
sheet over the next item down. The alignment along the edge is deliberately not an option - a
tooltip is centred on its anchor, which is what lines a row of them up - and
`button_options_t::tooltip` carries no side, so a control that wants one calls `ui::tooltip` after
itself:

```cpp
ui::icon_button(frame, set, index, "##files", {.kind = ui::button_kind_t::secondary});
ui::tooltip(frame, "Explorer", {.side = ui::side_t::right});
```

Two things are the component's own. The delay is measured against **`hovered`, not `hot`**: a
tooltip belongs to the control the call follows, and a composite control - a field, a group - is
hovered while the item *inside* it is the hot one, so `item_t::hover_time`, which is the hot
item's alone, is 0 for it. The dwell is therefore kept in the state store under the anchor's id,
which also puts the delay where it belongs - it is a component's policy, not something the core
should have an opinion about. It is put back to nothing while the anchor is held or while
anything is being dragged: a tooltip over a gesture is in the way of it.

And a forced `hovered` scope shows one with no pointer at all. That is the only way a headless
`--screenshot` run can picture a tooltip, since such a window is never focused. A control that is
`disabled` is never hovered - the same rule that makes it take no press - so an explanation of
*why* it is disabled belongs beside it (`field_message`) rather than on it.

**The tag input, and the editing element under it.**

```cpp
ui::tag_input_t tags = {};                        // caller-owned; clear_tags() hands it all back
ui::add_tag(&tags, "roughness");
if (ui::tag_input(frame, "Keywords", &tags)) { /* the tags changed */ }
```

Enter or a comma commits what has been typed as a chip, Backspace in an empty entry takes the
last one back, the x on a chip removes that one, and **leaving the field commits what is left in
the entry** - an entry with chips beside it has no room for a placeholder, so text abandoned
there would vanish silently. The frame is a wrapping row whose children are the chips and then
the entry; the entry is a grow child with a floor, so the solver drops it to a line of its own
rather than squeezing it below the width a word needs, and the frame grows downward. `tag_input_t`
and its three functions - `add_tag`, `remove_tag`, `clear_tags` - are the caller's data and the
rules over it, so they take no builder and work as well outside a frame as inside one.

Underneath it is the editing element (`pyco_base/src/ui/components/editing.cpp`), which every
text-taking control in this library is built on and which is the only place a caret is placed.
Three things about it are worth knowing from outside:

- **The frame carries the look, the value element inside carries the keyboard.** A field's border
  turns to `focus_ring` when the element inside it has focus, and that element asks the core for
  no ring of its own - a ring around the value alone, inside a frame, is not what a field looks
  like anywhere. It is why `child_id(parent, label, key)` exists: the frame is declared first and
  has to ask about a child that does not exist yet.
- **The `text::editor_t` lives in the state store only while the element has the keyboard.** An
  idle field is its text, drawn, and costs nothing; focus arriving loads the caller's array into a
  fresh editor and records an undo mark (what Escape reverts to), and focus leaving commits and
  releases it through the store's release hook. A value changed behind a focused field is noticed
  and reloaded, with the caret at the end.
- **What the editing core refuses is not the editor's.** `apply()` returning false means the
  command did nothing, so the chord routes on: that is how Enter commits a single-line field
  (`insert_newline` is refused), how Tab moves focus out of one, and how Backspace at the start of
  an empty tag entry reaches the tag input and takes the last chip back. Escape is declared on the
  element *only while there is something to revert*, so an unedited field inside a dialog lets it
  through to the dialog.

The element draws its own text idle or focused - the selection behind the glyphs, the glyphs, the
IME's preedit underlined, the caret over everything, scrolled so the caret is inside the element -
rather than handing an idle field to a text leaf, which would move the glyphs by half a pixel the
moment it was focused. The caret's blink is measured from the last time the caret moved, against
`time(builder)`: one value for the whole frame, so every caret on screen blinks together and a
headless run drives it. "The caret moved" is the editor's version, which is the text and the
carets and nothing else - a field applies the caller's options to the editor *every* frame, since
a form may lock a field mid-edit, and a version that moved for that would restart the blink every
frame and pull a text area back to its caret forever.

Several lines are the same element with one difference: the drawn lines come from the editing
core's line cache, one paragraph per logical line, and the same paragraphs are handed to the
editor for vertical motion - so Up and Down walk the *view's* lines, and a wrapped line is
several of them rather than one step.

**The tree view.** The caller owns the data and the state; the component owns the interaction.
Nodes go in **depth-first with a `depth` on each**, which is the only shape a tree is ever really
in - a scene graph walked, a directory listing, an outline - so nothing has to be built into a
child-pointer structure to be shown:

```cpp
static ui::tree_t tree;                              // the caller's, persisted like any other state
const ui::tree_node_t nodes[] = {
    {.id = 1, .depth = 0, .label = "assets", .has_children = true},
    {.id = 2, .depth = 1, .label = "shaders", .badge = "3", .has_children = true},
    {.id = 3, .depth = 2, .label = "cube.psl", .figures = &ui::builtin_icons(), .icon = file},
};
ui::tree_event_t event = ui::tree_view(frame, &tree, nodes, count, {.multiple_selection = true});
if (event.activated) { open(event.activated); }
```

`tree_t` is two sorted id lists (what is expanded, what is selected) plus the active row. Ids are
the caller's and stable; **nothing is keyed by index**, so the array can be rebuilt every frame.
`default_expanded` decides which list is the exception: a scene hierarchy opens open and the list
holds what was collapsed, a file browser opens closed and it holds what was opened - either way it
holds only what the person changed, which is what makes it worth persisting.

- **The tree is one item, and no row is focusable.** It carries the keyboard for all of them, so
  the arrows, Home / End, Page Up / Down, Enter and F2 are its declared chords rather than a focus
  order over the rows - and Tab leaves the whole tree, as one control. The active row wears the
  ring instead, which is the row the arrows move *from*: a different thing from the rows selected,
  and drawn only while the keyboard is what is driving (or a scope forces `focused`, which is how
  a gallery and a golden image picture it).
- **Type-ahead** reads `item_t::typed`, not key codes: the tree item takes text input and has no
  editor behind it, so letters arrive as typed under any keyboard layout. A second letter refines
  the same word, a second of quiet begins a new one, and a letter that matches nothing leaves the
  selection alone - a mistype must not throw it away.
- **Multiple selection** is ctrl (cmd on macOS) to toggle and shift to take a range from the
  anchor. The anchor does not move on a range press, which is what lets a second shift-click grow
  or shrink the same range instead of walking it away from where it started. The mouse and the
  keyboard build the same selection through the same call.
- **The expander is its own item inside the row**, so the innermost item takes the press: a press
  there toggles and never selects, and the row needs no geometry test to tell the two apart.
- **The guides are drawn into each row's own buffer** - a through-line for every level whose
  subtree continues below the row, and a branch into the row that stops at an elbow on a last
  child. A row is an element and its buffer is clipped to it, so this needs no arithmetic back
  into the container's space. Depths past 32 draw none: the bookkeeping is a 32-bit mask.
- **A filter** (`options.filter`) is a case-insensitive subsequence over the labels; a matching
  row keeps the ancestors that lead to it visible whether or not those were expanded, and while
  the filter is up the shape is the filter's - the expander is not the row's to change.
- **Rows virtualise through spacers**, not a virtual container: a tree's extent is
  `row_count * row_height`, known before anything is laid out, and doing it with spacers keeps the
  whole component inside the declaration - which is what lets `tree_view` report a press on the
  frame it happened. Ten thousand rows cost what the visible screenful does.
- **A row is one control tall**, at the control size of the scope the tree is declared in. A compact
  tree - a file explorer's, an outliner with many rows - is `push_control_size(frame,
  control_size_t::small)` before `tree_view`: its rows are `theme_t::control_height_small`, and a
  button `row_callback` declares inside a row is small with it. There is no tree option for it, since
  the scope is the one place density is said.
- **A version control's changes panel is this tree as it is**: "Staged Changes" and "Changes" as two
  roots with a count `badge`, the files under the group each is in with `label_color`, `badge` (its
  letter) and `badge_color`, and a row's actions - stage, unstage, discard, or the whole group's from
  its root's row - as icon buttons `row_callback` declares while `row.item.hovered`. They are the
  row's own nested items, so a press on one never selects the row. The nodes are rebuilt from the
  app's status every frame, so a staged file stands under the other root the frame after.
  `examples/design_system`'s tree entry, **A changes panel**, is the recipe.
- **`tree_reveal`** selects a row alone, makes it active and scrolls it into view, expanding its
  ancestors on the next `tree_view` - which is the call that has the nodes. It moves the offset
  only as far as it must: a row already in view is left where it is, or an arrow key would
  re-centre the whole list.
- **A row's icon in a color of its own** (`tree_node_t::icon_color`) - a space's dot, a
  modified file's mark. `{}` (alpha 0) is the core's own, as for every color that names one: the
  text's, muted where the row is dimmed. Given, the icon alone is painted in it - the label keeps
  the text's - and a dimmed row keeps it at half its alpha (`SECONDARY_GLYPH_ALPHA`, the rule a
  tinted toolbar glyph follows where disabled): the color is what the row says, so dimming fades
  it rather than replacing it. A drag's image does not carry it: its one color is the label's too,
  and stays the core's own.
- **A row's label and badge in colors of their own** (`tree_node_t::label_color`, `badge_color`) -
  an editor's tree saying what changed against the last commit: the name and a status letter (`M`,
  `A`, `U`) in the change's color, a folder holding changes a `•` badge, an ignored file `dimmed`.
  Each is `{}` for the core's own (`text`, `text_muted`), and dimmed keeps a given color at half its
  alpha, by the icon's rule. The tree holds no status: the app fills the three per row each frame from
  what its version control answered (`examples/design_system`'s "Rows that carry a status",
  `examples/code_editor`'s explorer).
- **A row's label lit where a query matched** (`tree_node_t::highlights`, `highlight_count`) - an
  app's tree of rows it ranks by its own query, a fuzzy match's letters lit: the spans
  `text_options_t::highlights` takes, bytes of the label in the theme's `accent`, the label still
  at its place after the icon and the expander. Null is none; the spans are read while `tree_view`
  runs. (The tree's own `filter` keeps matching rows and lights nothing.)
- **`tree_rename`** puts a text field in place of the row's label, its expander's column and its
  icon kept where they stand - the icon in the row's own paint - so the name does not jump. Enter,
  or the keyboard leaving the field, ends it - and reports `renamed`, with the name in
  `tree.rename_text`, **where the name is another than the
  field was given**, an empty one included (refusing a name is the app's); Escape puts it back and
  reports nothing, whether or not anything was typed. A name left as it was is no rename: Enter
  on it, a press somewhere else, and an edit taken back all tell nothing. Enter and Escape hand the
  keyboard back to the tree, or a rename would leave the list dead to its own arrows until it was
  clicked again; a press somewhere else has said where the keyboard went. The field, its endings
  and that rule are the tile view's too - one function of the lists' (`_list_rename_field`).

**The row callback runs inside the row**, after its label and before its trailing inset, so what
the caller declares there lands at the row's trailing edge and is a nested item like the expander
is - a press on it takes the press and the row is not selected by it. That is where a lock toggle,
an overflow button, or a drop indicator goes:

```cpp
static void row(void *user_data, ui::builder_t frame, const ui::tree_row_t &row) { ... }
ui::tree_view(frame, &tree, nodes, count, {.drag_rows = true, .row_callback = row, .user_data = app});
```

**A drag from a row carries the app's own formats** when the options announce them
(`drag_formats`, `drag_provide`), so a scene's hierarchy is dragged into a reference field as well
as reordered:

```cpp
static bool provide(void *user_data, const uint64_t *nodes, uint32_t count, const char *mime_type,
                    allocator_t *allocator, void **data, size_t *size) { ... } // one function for Copy and for a drag
static const char *const formats[] = {"application/x-my-nodes"};
ui::tree_view(frame, &tree, nodes, count, {.multiple_selection = true, .drag_formats = formats, .drag_format_count = 1,
                                           .drag_provide = provide, .drag_operations = application::DROP_LINK, .user_data = app});
```

- **The provider is handed the nodes that are dragged, in tree order** - the selection when the
  pressed row is in it, the pressed row alone when it is not - and never left to read the
  selection. A press and the threshold inside one frame's events ask it before any declaration has
  run since the press, so the selection it would read is the one the frame before declared: the
  wrong rows. The tree takes the selection down in tree order for this, as each frame leaves it,
  since tree order is the caller's array and that does not outlive the frame - **into the frame's
  own memory** (`frame_allocator`), with the app's provider beside it, and never into the `tree_t`:
  the provider is asked in the next frame's input, and between the two the app may clear its
  tree, free it or move it.
- **A drag that begins on an unselected row selects that row alone**, the cursor and the anchor on
  it, so what is carried is what is visibly selected - the rule a context click follows, for its
  reason. The modifiers held do not change it: during a drag they say the operation. One that
  begins on a selected row leaves the selection alone. (This holds for `drag_rows` too.) It is
  made true by asking the frame before's record of the drag what was dragged
  (`_list_drag_select`, the lists' own), after every row's click - so in a stalled frame whose
  events hold a click on another row and then the press and the threshold on one of two selected,
  the two are carried *and* the two are selected, whatever the click in between said. **The
  record is kept for every drag a row sources, the reorder's too**: a tree with `drag_rows` and no
  formats of the app's is handed no provider and is dragged by its selection all the same, so an
  app that moves every selected node on a reorder's drop still has that selection when the drop
  is told.
- **A row among those dragged takes nothing of its own drag**: the rows the drag carries - the one
  it began on and, where that was selected as the drag began, every row selected then - declare no
  `drop_target` while it runs, so a folder is not offered its own selection, and what lies behind
  such a row is whatever lies behind a row that takes nothing. Decided from **the drag's own bytes
  and nothing remembered**: every drag a row sources carries a format of the components' own beside
  the app's (`own_format("list-item")`, which an app listing `drag_payload_t::formats` will
  see) naming the tree, the row it began on and **every row it carries** - the very ids the app's
  provider is handed, out of one record. Not the selection: a drag is a copy made when it begins,
  and the selection goes on being the tree's - an arrow under a held drag moves it, and an app may
  set it at any time - so a row asked "am I selected, and is the dragged row" answered for
  something the drag no longer was, and a carried folder lit under its own drag. A courtesy and not a guarantee -
  a folder moved into its own *descendant* is the app's to refuse, and in the frame a drag begins
  the rows were declared before there was a drag to know of.
- The image is the tree's: the pressed row's icon and label, and how many are carried.
- **One drag has one set of operations.** `drag_operations` is what the app's formats allow (0 = a
  copy); with `drag_rows` as well the same drag carries the reorder's own format, and a move is
  among its operations for that. So a target outside the tree that takes the app's format *as a
  move* is given one even where `drag_operations` did not say so - the row hears of it like any
  source (`row.item.drag_ended`, `row.item.drop_operation`). The alternative, a reorder taken under
  whatever the app's formats allow, would put a copy's plus on every reorder.
- `drag_provide` and `user_data` are called after `tree_view` has returned, from the next frame's
  input: they must still be there then. The `tree_t` need not be - a tree cleared with a row held
  still begins the drag the row was pressed for, and the provider is handed that row.

**What a row takes** from a drag that is not its own tree's reorder is `drop_target` - the app's
formats, matched by the core, with the core's highlight on the row and the drop on the row's item
(`row.item.dropped`, `row.item.drop`; `row.drop_source` stays 0, no node of the tree's being
named). A row declares **one** target, by what the drag in flight is: its own tree's row under
`drag_rows` is the reorder and nothing else, anything else is offered `drop_target`. A
`tree_node_t::no_drop` row takes none of it - a file under a folder that takes files - while a
reorder still lands before or after it, a row being also the place between two rows.

**A drop anywhere in an open folder** (`tree_options_t::drop_block`): a `no_drop` row hands
a drag `drop_target` takes to its parent's row, where that one takes it - never further, and nothing
at depth 0 - and is told the drop itself; `tree_row_t::drop_into` says the node it aims at (filled
with the option off as well: the row itself where it takes the drop). The aim and every shown row
under it light as one block - a `no_hit` box over them the hovered row names through
`drop_highlight` - clipped by the view, and lit where the aim is scrolled out above; a shut folder's
block is its row. **Nothing lights where a drop would do nothing**, for this tree's own drag, by its
bytes: every carried row already a child of the aim (a carried row not shown counts as not one), or
the aim among those dragged or under one; the drop is still taken and told, unlit, and the app
answers it. A reorder under `drag_rows` is untouched.

**A shut folder springs open** when a drag is held over it for `DRAG_SPRING_DELAY`, and stays open:
how a drag reaches a row that was inside it. Only **while the tree's rows take that drag** - its own
reorder, or one that offers a format of `drop_target`, read as the tree declares - because a tree
that takes nothing from a drag should open nothing under it: a file tree in a sidebar would open
its folders under a text selection carried across it to the editor. (A dock tab is different: the
panel behind it is what may take the drag, and the tab cannot know.) A `no_drop` folder springs
too, opening it being how the rows inside it are reached. The tree says so as its expander's press
does - `tree_event_t::toggled` - since an app that loads a folder's children when it opens has to
hear it. A drag held over an open folder does nothing.

`row_cursor` is the pointer over a row, and one of the few decisions the component genuinely cannot
make for itself: the library's language is the hand wherever a press *acts*, and whether a click on
a row acts or only selects is a fact about the caller's data. `arrow` is the default and what every
desktop file manager shows over a list; `pointer` is for rows that do something, which is why
`examples/code_editor`'s explorer asks for it - a click there opens the file. It covers the row's
expander as well, since a row is one thing to aim at.

`drag_rows` makes every row a drag source and a drop target on the core's drag and drop: a row
carries its node in a format of the tree's own, moved, pictured by its icon and label, and a row
takes that format **only while the drag in flight is one of this tree's rows** - which it reads
out of the drag's bytes as it declares, so a row of another tree never lights one of this, and the
rows light from the frame after the one the drag began in. The component reports who is over
whom - `row.item.drag_over`, `row.item.dropped` and `row.drop_source`, the **node** id out of the
bytes - and the row a drag is over reads `row.item.pointer` in its own space, which is where a drop
before, into or after it is decided. The rows ask for `no_drop_highlight`, since what a drop on a
row means is the caller's to draw - a line between two rows, a tint over one - and the core's wash
over the whole row would say "into" for all three; the image that follows the pointer is the row's
icon and label, and the tree is scrolled by a drag that rests at its edge like any other
container. What a move *means* is the caller's data question, so the
caller answers it after `tree_view` returns, by moving a slice of its own array. A row's drag
**outlives the row**: the tree declares only the rows its window shows, and one dragged to the
edge of a long tree scrolls out of it with the drag still in flight (**Drag and drop**, "Every
end") - so the row a drop lands on may be one that was nowhere on screen when the drag began, and
the dragged row hears the outcome only if it is on screen then. Three things the callback needs for
a re-orderable list, all of which the gallery's third tree shows:

- **The level an edge drop lands at comes from the pointer's x**, through `row.content_x` and
  `row.indent`: one indent step per level, so sliding left walks the insertion back out of the
  nesting, with the drop line's left end following. Without it an edge drop can only land at the
  target's own depth - and a tree whose tail is deeply nested then has no level 0 left to aim at.
- **A drag is offered no drop target of its own row** - right for the middle zone, since dropping
  a row onto itself means nothing - but a row's *edge* is a boundary rather than the row, and on
  the last row its after edge is the only handle on "below everything". The source row works that
  edge itself from `row.item.pointer`, which an item goes on reading in its own space for as long
  as it is active, past its own edges included; the level has to be remembered while the drag runs,
  because by the frame `drag_ended` is reported the gesture has let the pointer go.
- **A row let go on its own edge is `drag_ended && released`.** Escape and lost input end the drag
  too - `drag_ended`, with nothing taking it - and a cancelled drag must move nothing; `released`
  is what a release says and they do not. What was remembered for the drag is forgotten whenever no
  drag is to be seen after the tree is declared, since the dragged row may not be there to hear
  the end.

**The table view.** The inspector-grade table: dozens of columns, thousands of rows. Rows are the
caller's ids **in display order**; cells are *pulled* through a callback, so only the visible
screenful is ever asked for and the table never copies, sorts or stores data:

```cpp
static ui::table_t files;                 // the caller's, persisted like any other state
static core::table_column_t columns[] = {
    {.id = 1, .label = "Name", .minimum_width = 120.0f, .sortable = true}, // no width: it takes what the rest leave
    {.id = 3, .label = "Size", .width = 90.0f, .sortable = true, .right_aligned = true},
};
ui::table_event_t answered = ui::table_view(frame, &files, columns, count, ids, row_count,
                                                  {.multiple_selection = true, .striped = true, .cell = cell});
if (answered.sorted) { sort_my_rows(answered.sorted, files.sort_descending); }
```

- **The column geometry is the table's own state, not the layout's.** A resize the person made beats
  a declared width; a width of 0 is a stretch column sharing the room the fixed ones leave; every
  column is held at or above its floor. The resolved widths are prefix-summed once, and the header
  and the body both declare from that array - so a cell sits under its own heading without either
  measuring the other, which declaration could not do anyway: it never reads this frame's solve. A
  cell's x is a lookup rather than a running sum, which is the model the data grid needs at sixteen
  thousand columns.
- **A table with less room than its floors need scrolls horizontally** rather than crushing a
  column, because a floor that can be violated is not a floor.
- **The header does not scroll vertically with the body and does scroll horizontally with it** -
  two children sharing one offset through the store. Frozen columns are that construction one
  level in.
- **Sorting is an event, not a service.** A sortable heading reports which column and turns its own
  order over (a new one starts ascending); `table_t` holds `sort_column` and `sort_descending`, and
  the caller reorders its own array. Nothing else would let a database cursor back the same table.
- **Resizing** is a grab strip over each column border, declared *after* the headings and placed
  absolutely, so the topmost item takes the press - a strip sharing space with a heading would sort
  the column instead of resizing it. The drag is absolute travel from the press over the width the
  column had *then*, never accumulated deltas, and its growth stops where the stretch columns would
  go under their floors: measured once, at the press, because a limit recomputed from the live
  layout is a limit the drag's own writes move.
- **`reorder_columns`** makes a heading draggable - the gesture, which carries nothing. A press
  that stays put sorts and one that
  travels reorders, so the two gestures never fight - a drag never reports a click. The drop is
  reported once, on the release, as `reordered` (which column) and `reordered_to` (the index it
  belongs at, counted with the column already taken out); the array is the caller's, so the caller
  moves it. A drop on either side of where the column already is reports nothing.
- **The table is one item and no row is focusable.** It carries the keyboard for all of them: the
  arrows, Home / End, Page Up / Down and Enter are its chords, and Tab leaves the whole control.
  The active row wears the ring while the keyboard is driving (or a scope forces `focused`), and
  `table_reveal` scrolls only as far as it must.
- **Selection is the tree's, through the same shared rule** - ctrl (cmd) toggles, shift ranges. The
  cursor (`active`) and the anchor are two different positions: the cursor follows every press and
  every arrow, the anchor stays put through a shift one. One field doing both jobs is why a second
  shift-arrow used to rebuild the same range instead of extending it.
- **A striped row and a selected row must not be able to look alike.** `table_stripe` sits a few
  percent off the *surface the rows are on*, and on the far side of it from `surface_hovered` and
  `surface_active` - a stripe drifting towards those is a striped row that reads as hovered and a
  selection nobody can see.
- **`gridlines`** puts a rule on every column border and under every row, in `border` - what turns
  a list of rows into a grid of cells, and what a sheet wants where a file list does not. It is the
  table's to draw and not the app's: the column geometry is the table's own state, and re-deriving
  it outside would be a second copy of the column solve. Each row draws its own rules into its own
  buffer, so they cost what the visible screenful costs and follow the horizontal scroll for free.
- **`row_callback`** runs inside the row, after its cells. Unlike a tree row, a table row has no
  slack to declare into - it is packed exactly by its columns, which is what keeps every cell under
  its own heading - so a decoration there is placed by the caller, `position_t::absolute` over the
  row from `item.rectangle`. A control that belongs in the grid of the table is a column.
- **A drag from a row carries the app's own formats**, exactly as a tree's row does and through the
  same provider type (`drag_formats`, `drag_format_count`, `drag_provide` - a `drag_ids_provide_t` -
  and `drag_operations`, 0 = a copy), so a browser's list mode drags what its tile mode and its
  folder tree do with one function of the app's. The provider is handed **the rows that are
  dragged, in display order**: the selection when the pressed row is in it, the pressed row alone
  when it is not. A row is selected at its release and a drag has none, so a drag that begins on
  an unselected row selects it alone - what is carried is what is selected, by the lists' own rule
  (the tree's, above). The image is the table's: the row's first cell, and how many are carried.
  The table's record of a drag is the frame's own memory: `drag_provide` and `user_data` must
  still be there in the next frame's input, the `table_t` need not be.
- **`drop_target`** is what a row takes from a drag, with the core's highlight on the row and the
  drop on `table_row_t::item` (`dropped`, `drop`). **`row_takes`** is the table's `no_drop`: a tree
  says it on the node it hands over, and a table is handed no rows, only how to draw one - so it
  asks, `bool row_takes(user_data, row_index, row_id)`, as each row is declared: for the rows on
  screen and no others. A row among those dragged - a row the drag's own bytes name, as in the tree,
  wherever the selection has gone since - takes nothing of its own drag, and is not asked.

**The tile view.** What an asset browser is made of: a virtualised, wrapping grid of tiles - a
picture and a name each - with the selection rules every list here shares, a marquee, rename in
place, and the selection dragged as one payload.

```cpp
static ui::tile_view_t tiles;   // the caller's: the selection, the cursor, a rename in flight
static void show(void *user_data, uint32_t index, uint64_t id, ui::tile_t *out) // pulled for the tiles on screen
{
    const asset_t &asset = ((project_t *)user_data)->shown[index];
    out->label = asset.name;
    out->detail = asset.kind;
    out->picture = asset.thumbnail; // {} while there is none: the icon stands in
    out->figures = &ui::builtin_icons();
    out->icon = asset.icon;
    out->no_drop = !asset.folder;
}
ui::tile_view_event_t told = ui::tile_view(frame, &tiles, ids, count,
    {.tile = show, .label = name_of, .user_data = &project, .tile_size = size, .details = true, .zoom = true,
     .multiple_selection = true, .marquee = true,
     .drag_formats = formats, .drag_format_count = 2, .drag_provide = provide, .drag_operations = application::DROP_COPY | application::DROP_MOVE,
     .drop_target = &takes_files});
if (told.activated) { open(told.activated); }
if (told.dropped) { move_into(told.dropped_on ? told.dropped_on : shown_folder, told.drop); } // 0 = the background
if (told.tile_size > 0.0f) { size = told.tile_size; } // the zoom's answer: the caller keeps it
```

- **The ids are an array in display order and the content is pulled** - the table's shape. The view
  is said over ids (the selection, the cursor, a reveal), and four things in it need the *place* of
  a tile that is not on screen: the arrows, a range, the marquee, and the order a drag carries. With
  the ids to hand a place is a search of an array, and `tile()` is asked only for what is drawn: a
  hundred thousand tiles cost a screenful, on the first frame too. **Type-ahead walks `label()`** -
  a tile's label with no picture asked for - through the lists' own matcher, so a walk past a
  thousand tiles decodes no thumbnail; without that door there is none.
- **It is a virtual item, and the geometry is arithmetic.** A cell is the picture's square over its
  label's lines - two for the name, a third where the view says `details` - the same for every
  tile, never narrower than `TILE_LABEL_EMS` of the font however small the picture. As many columns
  as the width holds with `TILE_GAP` between them, the slack shared across the gaps so a row is
  flush on both sides. The columns come from **this frame's width**, which only the solve has, so
  the tiles are declared inside it: the first frame and the frame of a resize are already right.
  What a tile reports is read at the top of the next call through `interaction` - which answers
  from that frame's resolve, so nothing is late by it. The one thing a frame behind is the scroll
  *extent*, said at declaration from the last layout.
- **Lifetimes.** `view` and the callbacks with their `user_data` are read inside `end` and must
  outlive the frame, not the call. What an app builds on its stack is **copied at the call**: the
  ids (eight bytes a tile, into the frame's own memory), the `drop_target_t` and both lists of
  formats. `drag_provide` is asked in the *next* frame's input and must still be there then; the
  `tile_view_t` need not be - cleared, or moved, with a tile held, the drag still begins.
- **The selection is the press's.** A press selects, Command / Control toggles, Shift takes the
  range from the anchor in reading order (the anchor does not move on a range press). **A press on
  a tile that is already selected leaves the selection alone until its release** - it may be the
  start of a drag of all of it - where it does what the press would have done if it never became
  one. A press on the background clears; a context click selects an unselected tile first. (The
  tree and the table select at the release; that is theirs, and older.)
- **The keyboard** is one tab stop: Left and Right step a tile, Up and Down a row keeping the
  column (Down above a short last row goes to the last tile), Home and End, Page Up and Page Down
  by the rows the view holds, Enter activates, F2 renames, letters jump by label. Delete is the
  app's command and is not taken.
- **The marquee** (`marquee`, with `multiple_selection`) is a drag that begins on the background:
  a hairline in the accent, selecting every tile it crosses, live, adding to what was selected with
  Shift or Command. **It lives in the content's space** - its anchor is a point of the content and
  its other corner the pointer through this frame's offset - so it grows as the view scrolls under
  a pointer that is standing still. **What it crosses is arithmetic, not what is declared**: a
  tile's square or its label's area, known from the row and the column, so most of what a long
  marquee selects was never pulled. It scrolls the view by the core's edge scroll opened to a
  gesture (`edge_scroll`, above). **Escape puts back the selection the gesture began with** - taken
  at the background's press, before that press cleared - and the rest of the gesture does nothing.
- **Rename** (`tile_view_rename`, F2) makes the tile's name a field holding the keyboard, by the
  tree's rule and the tree's function: Enter, or the keyboard leaving the field, ends it - and
  reports `renamed` where the name is another than the field was given, an empty one included
  (told by the call after - the field is declared in the solve); Escape puts the text back and
  reports nothing, whether or not anything was typed, and the keyboard returns to the view; a name
  left as it was tells nothing. **What fits on a label line fits in its field**: the frame
  is the label's line and the field's own padding on either side, standing a little past the cell.
- **A drag from a tile** carries the app's formats through `drag_provide`, handed **the tiles
  dragged in display order**. A tile is selected at its press, so **what the press left selected is
  what is carried**: a plain press on an unselected tile has made it the selection and it goes
  alone; a toggle or a range press has taken it in, and the drag carries what the person is
  looking at. The one timing that differs is a stalled frame's - the press and the threshold
  inside one frame's events, where no declaration has seen the press: the tile goes alone whatever
  is held, and is then selected alone, so the view shows what is carried and never more than was
  pressed. The image says how many; the dragged tiles are drawn dimmed while it runs.
- **What the view takes** is `drop_target`, on every tile that does not say `no_drop` and on the
  background, with the core's highlight on whichever the drag is over. The event says `dropped` or
  `drag_over` with the tile beside it, **or 0 for the background - a flag, never a sentinel in the
  caller's id space**. **A tile among those dragged takes nothing of its own drag**, as a row of the
  tree and the table - the tiles the drag's own bytes name, and dimmed by the same answer, whatever
  a key or the app has made of the selection since: what lies behind it is the background's, so a
  file let go on itself is let go in its folder - a move that changes nothing, a copy that duplicates. **The tile a drop is told
  on is declared in the frame that tells it, wherever the window is**: the drop is read at the top
  of the call, and the same frame's events may have scrolled the view since the release - a wheel
  notch, a press on its own scrollbar - so the solve would otherwise leave out a tile the app has
  just been told about, and the core would say `drop_target_gone` of a drop nobody missed.
- **The zoom** (`zoom`) is Control or Command with the wheel, and a pinch; the bare wheel scrolls.
  The view keeps no size: `tile_size` in the event is the answer, for the caller to hold and hand
  back, inside `TILE_SIZE_MINIMUM` .. `TILE_SIZE_MAXIMUM`.
- **A picture is fitted into its square**, its aspect kept (`image_size`, `rectangle_fit`): a
  thumbnail is whatever shape its picture is - `image_thumbnail` gives the picture and not a padded
  square - and centring it is the tile's drawing.
- **Where a tile is, for the app**: `tile_view_id(builder, view, tile)` is the element a tile is,
  and for `tile` 0 the view's own - the one that scrolls. A tree and a table hand their row
  callbacks a rectangle; a tile is pulled and never declared by the app, so this is its door, as
  `grid_header_id` is a header's and `code_gutter_id` a gutter zone's. `element_result` of it says
  where the tile was last drawn (and `present` false for one that is not on screen - a tile outside
  the window is no element), `scroll_offset` / `set_scroll_offset` of the view's own is how a folder
  just opened is shown from its top, and `open_popup_anchored` takes either. **An id is where an
  element is declared**, so the call folds the scope it is made in: ask it where `tile_view` is
  called, or it names a view nobody declares and nothing reports it.

The spreadsheet-grade grid - both axes virtualised, merged cells, range selection, in-cell editing,
a fill handle - is a separate, later component. What it inherits from this one is the
column model, the frozen-pane construction and the selection conventions; not this API, because a
handful of named columns and sixteen thousand anonymous ones are not the same thing to describe.

**The property grid.** The inspector: a label column, a value column, and the caller's ordinary
fields in it. A row is a **layout context, not a control** - two columns, their divider, the
collapsible groups, the filter, the modified marker and its reset - so a row's value is a
`text_field`, a `number_field`, a `color_field` written exactly as it is written anywhere else.
Nothing here is a "property editor": a field that needs a grid-only variant is a gap in the field.

```cpp
static ui::properties_t inspector;        // the caller's: the label column and the collapsed set
if (ui::begin_properties(frame, &inspector, {.filter = search, .striped = true}))
{
    if (ui::begin_property(frame, &inspector, "Name"))
    {
        ui::text_field(frame, "##name", name, sizeof(name));
        ui::end_property(frame, &inspector);
    }
    if (ui::begin_property_group(frame, &inspector, "Transform", {.summary = "world"}))
    {
        if (ui::begin_property(frame, &inspector, "Mass", {.modified = mass != 1.0f}))
        {
            ui::number_field(frame, "##mass", &mass, {.step = 0.1, .unit = "kg"});
            if (ui::end_property(frame, &inspector).reset) { mass = 1.0f; }
        }
        ui::end_property_group(frame, &inspector);
    }
    ui::end_properties(frame, &inspector);
}
```

- **Every call takes the grid.** There is no ambient "current grid" here, as there is no ambient
  current tree or table: the columns, the open row and the stack of open groups live in
  `properties_t::_frame`, and the caller handing the same struct in each time is what makes them
  reachable. The imgui engine kept them in a per-context slot instead, which is also what made
  "a grid is already open" a rule over the whole context rather than over one object.
- **Every begin/end pair follows the popup rule, not the panel rule**: end is called only when
  begin returned true. A row that a filter skipped and a group that is collapsed declare nothing
  at all, so there is nothing to close - and the caller skips its field with them, which is what
  makes the filter cost nothing rather than hide what it has already built.
- **A row measures itself.** A row box is a `fit` over its value cell with the grid's row height
  as its floor, so a control taller than a row makes a taller row in the frame it appears. The
  imgui version stored what a row's content measured and applied it on the next frame.
- **The divider is one absolute item over the whole grid**, declared last, so it spans the rows
  however many they came to and the topmost-item rule hands it the press over every label surface
  and group header it crosses. Its drag is answered at `begin_properties`, where the columns are
  decided, so the boundary moves in the frame the pointer does; the travel is absolute from the
  press over the width it began at, so running into a minimum and backing off releases it. The
  width lives in `properties_t::label_width` and only a drag writes it: an app persists it beside
  its window size.
- **The rule between the columns is drawn in `border`, never `divider`.** `divider` is every
  preset's `background_recessed` - which is what makes a pane's sash melt into the chrome - and
  this rule has two columns of one surface either side of it. On the light presets it came out at
  248 against a 239 surface: a *lighter* line where a separator has to be darker.
- **A group is a box, and that box is its id scope** - so two groups may hold a row of the same
  name - and it is also the element its tally is kept under. A filter forces every group open (a
  match inside a closed one could never be found), and a group with no matching rows disappears
  with them one frame later, because a header is drawn before its rows are known. A hidden group
  still declares an empty element: the tally that hid it is state under that id, and state
  outlives only an id that is declared - without it the group would count again, come back, and
  hide, once per frame.
- **The modified marker** is an accent strip at the row's leading edge plus the label at full
  strength instead of muted, and a revert button at the label column's trailing edge that shows
  while the row is hovered. The strip's width and the button's are held back whether or not they
  are drawn, so a label never jogs sideways as either comes and goes. The row is a container item
  purely so that "hovered" means the pointer anywhere in it - true while a scrub runs, which is
  exactly when the button must not blink out.
- **`end_property` reports the row's chrome and never its value**, which is the field's own
  `field_event_t`: `reset` (the revert), `activated` (the label clicked) and `context_menu` (right
  click, with the row left as the anchor for an `open_popup` right after).

#### Dragging a label scrubs its number

A numeric row's label takes a drag - the gesture, carrying nothing - whose deltas the core reports
on the **value's** own element - `item_options_t::drag_target`, which exists for this - so the
number field's scrub runs
unchanged and cannot tell a label-driven drag from its own. That is the right way round: the value
is what is being dragged, whoever grabbed it. One gesture, one code path, and `dragging(frame)`
names the value.

The two ends find each other on the row's **value cell**, the one element both of them can name:

- the grid marks the cell it opens (a state entry under the cell's id),
- a control declared **directly** inside a marked cell answers with the id of the element a scrub
  would land on - `number_field` does, and answers 0 while its editor holds the value, since what
  is there then takes text and not deltas,
- the row reads that answer on the next frame and points its label's drag at it.

One frame late, like every other item option the core reads from the frame before the input it
applies to, and stable because the id is: until the answer is in, the label takes no drag
at all, so a press on a row nobody has drawn twice is an ordinary press rather than a swallowed
drag. A control the caller wrapped in a box of its own is not *in* the cell and offers nothing -
which is also why a vector field's components do not: the label of a row holding three numbers has
no one number to drive.

**A node tree's outline and a node's properties**. Two components over a
`nodes::tree_t`, in `ui/components/nodes.cpp`: the tree view and the property grid with the tree's
nodes and a node's columns as their rows. The app owns both states and hands the tree in each
frame; the library keeps nothing.

```cpp
static ui::nodes_outline_t outline;   // the caller's: expansion, selection, the active row; ids are node handles
static ui::properties_t properties;   // the caller's grid
ui::nodes_outline_event_t event = ui::nodes_outline(frame, &tree, &outline, {.move = true, .rename = true, .statistics = true});
nodes::node_t shown = {handle_t{outline.tree.active}};
ui::nodes_properties_event_t edited = ui::nodes_properties(frame, &tree, shown, &properties, {.rename = true});
if (nodes::valid(&tree, edited.followed))
{
    ui::nodes_outline_reveal(&outline, edited.followed); // a reference's click: what following means is the app's
}
```

- **The outline's rows** are every node in pre-order - `root` narrows it to a subtree - each its
  name or `#slot` muted, its type's name the badge, dimmed under a disabled ancestor. `filter` is the
  tree view's, over the labels; `type` keeps one type's nodes and the rows above them that place
  them. A build is O(nodes) - 1.6 ms at 100 100 roots in release - so the rows are **kept** while
  nothing they show moved: built again when `structure_version` or `labels_version` moves (a name
  or a flag of any node), the root or the type asked changes, or the tree is another - by
  `nodes::serial`, since a tree freed and made again may stand at the same address with the same
  versions. A column's write does not rebuild.
- **A drop moves the node** under `move`: the row's top quarter is before it (`attach_before`),
  its middle into it (`attach`, the last child), its bottom quarter after it - an open row's first
  child, else its next sibling's place. It is offered only where the tree takes it: not while
  `locked`, not into the node's own subtree, not under a parent `type_allows_parent` refuses. A
  refusal is the cursor's `not_allowed` and nothing else - never a line in the log. The event says
  what an undo needs: `moved`, `moved_from` (the parent it had) and `moved_before` (the sibling that
  followed it). Applied after the tree view returns: the rows are read the whole call. With several
  rows selected a drag moves the pressed row's node alone: the tree view's drop names one node.
- **A height** (`height`) is the whole outline's: the rows grow inside it and the `statistics` line
  sits under them, inside it (the line once fell below the box, onto what followed).
- **F2 renames** under `rename`, through `set_name`, an empty name clearing it; `renamed_from` is
  the old name out of this call's labels, good until the next call. A node with no name is offered
  an empty field, not its `#slot`. Without the option F2 opens nothing. A rename stays under a lock:
  a name is not structural.
- **The properties** are a header - the name (a field under `rename`), the type, the slot, enabled -
  then a group for the type's columns and one for each aspect it carries. A row is a column by its
  kind: a checkbox, a number with its description's range and step (an integer kind clamped to its
  width), a dropdown where the description names the values, a vector, a color, a string over the
  column's own bytes, a link for a node reference. A structure with members is a group of them,
  each by its own kind and by what it says: its range, step and value names, its line
  the row's tooltip, hidden, read-only and transient as a column's are read - and its column's flags
  over it. The transform's `local` is position, rotation and scale, each with the step its member
  says. **A float or a vector that says no step** steps by a hundredth of its range, else by 0.1 -
  the field's own would be a thousandth - and shows three places, or what a finer step needs, so a
  coarse notch never rounds away what was typed. **A quaternion is three angles**, X, Y and Z in
  degrees (a step of 1 unless said), turned into the quaternion by `quaternion_from_euler`. The angles
  shown are **held** in the ui's state store under the field's id, which carries the node: while the
  stored quaternion is the one they made (either sign, within 1e-6) they are shown as typed, so an
  edit never jumps and 90 at a pole is not turned into another triple; when it differs - another
  node, the game turned it - they are taken from the quaternion again. Showing them writes nothing.
  **A `COLUMN_ANGLE` float** shows degrees, its range and step in degrees, and keeps radians: 180
  typed holds pi. Read-only: `COLUMN_READ_ONLY`, a transient column (shown only with `transient`),
  the matrices (their translation), and a value whose size is less than its kind's
  (`value_kind_size`), shown as its byte count. Hidden columns
  wait for `hidden`; raw, handle and member-less structure columns for `raw`, as their bytes in
  hex. An edit writes through `field` or `aspect_field`, so the column's version and the node's
  move; the event's `changed` is every step, `committed` where an undo groups.

**Docking.** A dock of trees - split nodes over leaf nodes, each leaf a tab bar of panels - owned by
the caller as plain data, exactly as it was, and a tree per window it is shown in. The tree maths is untouched; the drawing and
the interaction are the core's:

```cpp
static ui::dock_t workspace;              // the caller's; round-trips through dock_layout
ui::dock_event_t docked = ui::dockspace(frame, "workspace", &workspace);
if (ui::begin_panel(frame, &workspace, PANEL_EXPLORER, "Explorer"))
{
    ...
    ui::end_panel(frame, &workspace);
}
ui::end_dockspace(frame, &workspace);
if (docked.layout_changed) { save_my_layout(); }
```

- **The dockspace is a container**, which is the one call the imgui version did not need. A panel is
  a child of the leaf it is docked in, and in the core an element is declared inside its parent - so
  `dockspace` opens a box and `end_dockspace` closes it. It is also where everything that draws
  *over* the panels goes, since a tree is drawn in the order it is declared: the drop preview, in a
  declared overlay.
- **A panel is a scroll container placed absolutely over its leaf's content**, and nothing else -
  where the imgui version needed a child window, a position pushed before it and the host's layout
  cursor put back after it. `end_panel` is called **only when `begin_panel` returned true**, the
  popup rule the rest of the library follows: a panel that draws nothing opens no box.
- **A tab bar is the solver's collapsing row.** What does not fit is hidden, read back next frame
  through `element_result(...).hidden`, and offered in an overflow menu declared only once
  something has been hidden. The selected tab carries a higher `priority`, so it is the last to
  fold - the imgui version had to bump it out of the hidden run by hand.
- **An app's controls on a bar give way before its tab**. The bar is one fold: its tabs'
  row folds with it (`collapse_with_parent`), so in a bar too narrow for everything the unselected
  tabs go first, then what `tab_bar_leading` and `tab_bar_trailing` declared, then the tab in
  front - never the name of the document the leaf shows while a "+" beside it stands. A side goes
  whole, its box the candidate, the trailing first (the last declared among equals). The gap
  between a side and the tabs is its box's own padding, so it goes with it and the tab gets every
  point the side held; the room at the bar's ends never folds. That room is the corner's system
  buttons where a side was declared and the larger of them and the tabs' offset where none was, so
  a bar whose side gave way stands its tabs at the corner's inset alone - the two differ only at a
  corner with the system's buttons. An app reads what gave way where it reads a tab's: its own
  control's `element_result` - `present` and `hidden` the next frame; one never declared is not
  `present`.
- **A close the app answers**. A panel whose `panel_options_t::asks_close` is set is not
  closed by its tab's close mark, its middle click or its floating window's close: the record's
  `close_asked` is set - the tab's click also told as `dock_event_t::close_asked` - and nothing moves,
  so no `layout_changed`. The mark stands until the app answers, since a modal asking "Save changes?"
  outlives a frame: `close_panel` closes it and clears the mark, `keep_panel` clears it alone. It
  blocks nothing meanwhile. Closing and showing the panel again would be no answer - a last tab's
  close collapses its leaf, and the tab would come back where the dock puts it, after a frame without
  it. A floating window's close closes its other panels and leaves the window standing while one
  that asks is left; the app reads the marks across `dock_t::panels`, so one question can name them
  all. `no_close` wins at the tab, and not at the window: a window's close takes its window. Neither
  flag is in a saved layout: a layout read back asks nothing.
- **A tab's second text and its tooltip**. `panel_options_t::tab_detail` is drawn after the
  label, dimmer - the folder that tells two "main.cpp" apart - and gives way first when the tab is held to
  its widest: elided at its end, gone whole once its room is narrower than its ellipsis, and only then the
  label, by the solver's rule `extent_t::shrinks_first`. `tab_tooltip` is the core's `tooltip()` on the one
  dwell, below the tab - in a floating window's titlebar too - flipped at the window's edge, a long path
  wrapping, and never while the tab is pressed, held or dragged. Both cached with the label, a frame late,
  inline in the record: the label's room is 256 bytes (any platform's longest file name whole), the second
  text's 128, the tooltip's 4096 (a full path), each cut at a codepoint with an ellipsis past it, so a cut
  text never reads as whole. The panel's one name everywhere but the tab and the "More tabs" row (where the
  second text is the row's trailing muted slot) is "label — detail": the floating window's title, which
  holds it whole (`DOCK_PANEL_NAME_CAPACITY`), its tab's and its panel's accessible name and its tab's drag
  image. A layout set or restored keeps the texts of a panel the dock already knows, as it keeps the
  label; one it does not know has them at its next `begin_panel`.
- **A panel the app hides**. An app that shows one workspace at a time begins the others'
  panels with `panel_options_t::hidden`: no tab, no content (`begin_panel` answers false), no drop, no
  row in "More tabs", no drag. The person's selection is never written: a hidden selected panel leaves
  `dock_node_t::selected` as it was, the leaf showing its first visible tab meanwhile and drawing it in
  front, so the panel shown again is in front again - and hiding and showing never set
  `layout_changed`, so a saved layout is the same bytes either way. A leaf whose panels are all hidden
  collapses - the other half of its split takes the whole, no divider, the ratio untouched - and comes
  back where it stood; a leaf below one that collapsed stands along the top and takes the top bar. A
  space hidden whole is an empty dockspace, one zone, its first leaf's centre. A floating window whose
  panels are all hidden is hidden by `dock_windows_update`, its window, context and place kept and its
  place not read meanwhile, and shown again with `application::show_without_activating`, so the window
  the person switched spaces in keeps the keyboard. The word is the app's each frame, cached with the
  label and made the frame's at the next `dockspace`, so every reader of one frame has one answer. A
  leaf whose panels all stopped being begun, none hidden, stands blank as it always has, and a panel
  hidden and then not begun at all falls to that rule: the first drawn tab takes over, written.
- **A close asked by a call**: `request_close_panel(dock, id)` is the tab's close mark
  and middle click from a command - an editor's Command+W closing the tab the keyboard is in exactly
  as its close mark would - and the dockspace's own close goes through it, so an app keeps no copy
  of the rule. It answers with a `panel_close_t`: `unknown` (no panel of that id), `not_docked`
  (closed already, or shown and its `begin_panel` to come) and `no_close` change nothing; `closed`
  is `close_panel`'s close, `layout_changed` at the next dockspace; `asked` is the mark a click
  sets, answered by `close_panel` or `keep_panel` the same way. No event tells a call's answer: the
  return value is it. A floating window's close shares only the second half - marked or closed -
  since `no_close` does not keep a window.
- **A tab comes forward under a payload drag held over it** for `DRAG_SPRING_DELAY`, through the
  very lines a press on it runs (`dock_event_t::selected` says so, and `dock_event_t::sprung` that it
  was a spring): how a drag from one panel reaches a target in a panel that was behind another tab.
  The tab takes nothing itself - any payload but a tab's own brings it forward, since what is behind
  it is what may take the drag. The tab may be in the bar of the panel the drag began in: that panel
  then goes behind, the drag's source stops being declared, and the drag goes on - a payload drag
  outlives the item it began on - to be let go in the panel that came forward. The source is told
  nothing at the end, not being declared then; an app that must know reads `drag_payload` in the
  frame the drag ends. **A spring moves nothing of the keyboard's**, so an app that gives a tab's
  view the keyboard on `selected` asks `selected && !sprung`.
- **A tab's drag is a payload**. The tab is a `drag_source` of the dock's own
  flavour, `own_format("dock")` - the dock's identity, its `dock_t`'s address, and the
  panel's id, as a move - and the dockspace's shell is an item whose `drop_target` takes it, with
  `no_drop_highlight`. So everything of **Drag and drop** above applies: the drag outlives the tab's
  element, **Escape cancels it**, its image is the core's - the tab's icon and label beside the
  pointer, in the app's color and face for the tab (`drag_image_t::label_color` and `face`) - and
  `drag_payload` answers for it, which an app that asks it of every drag reads for what it meant.
  The flavour is the process's own, so it is never offered to another application nor taken from
  one, and **no pattern but its own name takes it**: a trash that takes `*/*` inside a panel does
  not take a tab, and a target of another flavour on the way is passed, the walk going on to the
  shell. Over an open layer nothing docks, the walk staying in the layer. A tab being dragged brings
  no other tab forward, of its own bar or another's, and **its drag scrolls nothing in a panel**: a
  payload's edge scroll passes over a container in which no drop can land. A shell takes only its
  own dock's tabs, asked of the bytes as it declares and again at the drop. A tab is never picked
  up from the keyboard: it is no focus stop, and nothing names its element. Where the drop would
  land is geometry over the rectangles the last solve wrote - an insertion between a bar's tabs, a
  leaf's centre or one of its edges, or a band that splits the root - asked of the shell's own
  pointer while the drag is over it and of the **drop's own pointer**, where it was let go; and it
  is answered by the **next `dockspace`** before anything is declared, so the panels of that frame
  land in their new places rather than a frame later. **A point in a bar is an insertion in that
  bar**, at any height and beside any edge; the root's band is the dockspace's outer
  `DOCK_ROOT_BAND` on the left, the right and the bottom, and at the top the band of that depth
  **under** the bars along the top edge. The preview is drawn in a declared overlay over the shell,
  under the core's image, and **eases between zones**: where the zone under the pointer changes, its
  rectangle eases to the new zone's in the theme's fast duration - a half sliding to another half, a
  region shrinking into the insertion line - from where it is drawn now, asking for its frames until it
  settles; a preview that first appears stands at its target and fades in. The drop is the zone's,
  never the drawn rectangle's. Motion at 0 snaps, and `dockspace_options_t::no_preview_motion` snaps
  with motion on.
- **A tab over its own pane stays**. Its own pane is the leaf
  that holds its place: the leaf it is docked in, or while it is torn out the leaf of its held place.
  Where it - or its held place - is the only tab that pane's bar draws (a panel not begun is no tab
  there), every point of the pane is one answer: its sides, its centre, its bar, a divider's gap
  nearest it, and the dockspace's outer bands where that pane is the whole dockspace. The preview is
  the pane's content whole and stands still as the pointer moves over it; let go there, nothing moves
  and nothing is reported - no `selected`, no `layout_changed`. With other tabs the zones are as they
  are - a side splits it off, the bar reorders - and the centre stays. Torn out, where it
  stays it is **put back exactly**, by the cancel's own road: the panel in its slot in the bar, the
  held place gone, its space and that space's window with it - where a join would have appended it at
  the bar's end; no `selected`, and `layout_changed` for the tear's space gone. The outer bands of a
  dockspace of several panes stay a move, a split of the root at a half whose preview says so, and an
  app's drag names no panel, so its zones are as ever. The answer is the zone function's, handed the
  panel dragged, so the preview and the drop read one decision.
- **A dockspace takes an app's drags too, and says where by a panel**.
  `dockspace_options_t::drop_target` names the formats it takes besides its tabs, under the format
  rule as any target's. Such a drag over the dockspace is shown as a tab's is - the zones, the
  preview and its easing, the insertion line - and let go there is `dock_event_t::dropped`, with the
  `drop` as any target's and the **place** the preview stood at, reported by that frame's
  `dockspace` before any panel is declared; the dock makes no panel. **A target inside a panel is
  asked first**, by the walk, so a view that takes text keeps text dropped on it and only a drag no
  panel takes reaches the dockspace; a tab under it shows the line and still springs open. The
  shell is **one target by what is in flight**, a target having one set of operations: under an
  app's drag the app's, under this dock's tab its own (a move), and with nothing in flight its own -
  so an app's whole drag inside one frame's events lands on nothing there, the safe side. A place is
  `dock_place_t { leaf_of, zone, before }`: **said by a panel** - the one whose leaf it is in, never
  a leaf's index, which every split, join and collapse renumbers - so a place kept for a moment still
  names the leaf it was. `centre` is into the leaf (a panel already in it stays where it is), `tab` a
  position in its bar (in front of `before`, or at the end), and the four edges a split of the leaf;
  `leaf_of` 0 is the dockspace's own - an edge splits the whole of it, and `centre` is where a panel
  with nothing said goes, which in an empty dockspace makes its first leaf. **Every point of a
  dockspace is in a zone**: a point between two leaves - a divider's gap - is the nearer leaf's, its
  zone worked out as if it were inside that leaf's nearest edge, so the preview always says where and
  "taken" is always true; a tab let go there docks where the preview shows too. And an empty
  dockspace is one zone, its own centre.
- **`place_panel(dock, id, place)` docks a panel at a place**, as a tab dropped there would be, and
  says nothing about what is in front - `select_panel` says that, and **of a panel on its way it
  stands**: one never declared, closed and shown again, or docked with a place
  still to apply is selected where it lands - one request for a dock, the last said winning, dropped
  where its panel closes first - so an app that opens a document asks once. One not docked yet is remembered
  and docked there by its first `begin_panel` - the reason `move_panel_beside` gives: a tab bar is
  declared before every panel, so a panel docked before its `begin_panel` has given it a label would
  draw a nameless tab. A docked panel moves now, **unless what its place names is still on its
  way** - not docked yet, or docked with a request of its own not applied yet - when it waits, and
  moves the moment that one is placed, what waits for it next. Any other move of it, or a close,
  spends the request; a new word replaces the last. A place whose `leaf_of` is neither docked nor on
  its way when it is applied changes nothing; one that could change nothing - into the leaf a panel
  is already in, a split of a leaf away from itself while it holds nothing else - is no move. **A
  place may name a panel on its way**: that one is placed first, at most once a panel, so documents
  opened by one drop - the first at the place, each after it beside the one before
  (`move_panel_beside`, which is "a tab right after that one" and resolved when applied), one already
  open among them - come out in that order whatever order they are begun in; a cycle of requests
  ends where nothing was said. A change of the tree made after the `dockspace` - a panel placed, moved or
  closed on an event of the frame - draws every panel that is left where it was until the next
  solve, a collapse taking its sibling's rectangles as a split's moved half does; a new leaf's panel
  is drawn from the next frame. `examples/code_editor` is the worked shape: its tree's rows carry
  their files as `application::FORMAT_FILES`, as the Finder's do, and its workspace takes that as a
  link and opens each document where it was let go.
- **One dock, several spaces, a window each**. A dock holds a tree per *space* -
  the main space, and a floating space for each window of panels apart from it - and a dockspace
  shows **the space of its window**: the floating space handed that window, else the main space in
  the one window that shows it (`set_dock_window(dock, 0, window)`, else the first window a
  dockspace of the dock is declared in - kept as that window, or as that member's `frame_seed` where
  it has none, and given up when the window is no longer valid). So **every window declares the same
  `dockspace` and every panel**: `begin_panel` answers true only in the window whose space holds the
  panel, and a tab is drawn while its panel is declared in any window. A window that shows no space
  is an empty shell that takes nothing. A panel is declared under `box_t::id_root` - the dock's
  address and the panel's id - so in a share group its scroll, its views and its state are the same
  entries wherever it stands; a dock that moves in memory takes none of them with it. Every walk -
  the bars, the dividers, the drop's zones, the solve - is of the space shown; each space's root is
  its own parent, the main space's node 0. A tab of the dock let go on another window's dockspace
  docks there, the panel leaving its space - a floating space emptied by its last panel goes at
  once, and its window is no longer wanted. **Floating is the app's to turn on** (`dock_t::floating`):
  then a place may be a space of its own (`dock_zone_t::floating`, at `dock_place_t::rectangle` in
  desktop points), a place in a floating space is said by a panel in it (`dock_place_t::space_of`,
  which `dock_event_t::place` reports), and the layout keeps the floating spaces - one tree after
  another, the main space's first, a floating root carrying its window's rectangle and display
  (`dock_layout_node_t::rectangle`, `display`, `display_bounds`), restored on the display of that
  name else on the primary, inside its usable bounds. Off, a floating place is nothing and a layout's
  floating spaces are left out, their panels undocked; an app that does not float writes what it
  always wrote. **The dock asks and the app makes**: `dock_window_count` / `dock_window` (a space's
  id, its rectangle and display - read from its window each frame once it has one, a change being
  `layout_changed` - the window handed over and the panel to title it after), `dock_wants_window`,
  `set_dock_window` and `close_dock_window` (its close button: the space's panels closed, `show_panel`
  bringing one back to the main space; a panel that `asks_close` is marked instead, and the window
  stands while one is left). `dock_windows_t` does it over those calls: called once a
  frame before any context of the group is begun, it makes a window and a context in the group for
  each space wanting one and tells `made`, gives back each window no longer wanted after telling
  `gone`, titles each after its space's panel and answers its close button; every window's frame
  stays the app's. **A change of spaces asks every window of the group for a frame**
  (`request_group_frame`), carried out by the next dockspace - a panel moved into a window at rest
  is drawn there, and its tab goes from the window it left.
- **A tab is torn out, and docked back**, in a dock that floats. A tab's drag is
  over a dockspace once it is `DOCK_TEAR_SLACK` points inside its edge and stays over it to the edge -
  one rule for what lights and what a release takes, so a drag that brushes past an edge is not a
  drop - and a drag begun on a tab is over its own dockspace from its first frame. Past every
  dockspace of the dock the panel is **torn out**: into a floating space of its own whose window the
  dock follows the pointer with - made hidden and not focusable (`dock_window_t::torn`, since a window
  that took the keyboard while the button is held would end the drag), shown once it has laid the
  panel out, sized as the leaf with what stands round a floating window's dockspace, its tab under the
  point the tab was taken by - and hidden again over a dockspace, where the preview and the core's
  image say where it would land. **Its place is held until the release**: the tab stays in its bar,
  faded and with no close mark, and where it was the tab in front the leaf shows a placeholder - the
  panel's icon and name in the muted text color inside a dashed outline in `border`, never the
  accent, which is the preview's. Let go over nothing, the held place goes (a leaf of its own closing
  then, and not before) and the window stays where it was let go, focusable, raised, the panel given
  the keyboard there; let go on a dockspace, the panel docks there and the held place goes; cancelled
  - Escape, `drag_cancel`, input lost - everything is as it was. The last panel of a floating space
  holds no place: its window is what the drag moves, made wholly transparent over a dockspace and put
  back where it stood by a cancel. `panel_options_t::no_float` keeps a panel in its window: it tears
  out of nothing and no other window's dockspace takes it. What the dock asks of the core for it is
  general: `drag_payload_t::released` (let go, against called off) and `serial` (which drag, in every
  window of the group), `drag_place_t::window` / `desktop` / `located` (the window of the group the
  drag is over and where, in desktop points as `application` makes them), `set_drag_window` (the
  window the drag moves, asked below, and whether it is the drag's picture), and
  `application::set_focusable` with `window_description_t::not_focusable`.
- **Where a tab tears out is the dock's to say**: `dock_t::tear_out`, a
  `dock_tear_out_t`, read in a dock that floats for a panel that is not `no_float`. `dockspace_edge`
  (`{}`) is the default: past every dockspace of the dock, so whatever an app puts round its
  dockspace - a sidebar, a toolbar - is nothing to a tab, and a tab crossing it is a window.
  `window_edge` tears only past **every window of the share group** - over the desktop or another
  application's window, `drag_place_t::window` invalid - with the same slack inward at a window's
  edge as at a dockspace's: out at the edge, back in only `DOCK_TEAR_SLACK` points inside it, so the
  image and the window do not trade places along an edge. Inside a window of the group and over no
  dockspace that takes it, the tab is the core's image and its place is held, and let go there
  nothing moves; torn out and brought back in past the slack, its window is hidden again, and let go
  there it is put back exactly by the cancel's own road. What the end decides by is where the release
  was, as the last frame in flight left it - the frame a drag ends in says no place, and a window not
  yet laid out is not shown over nothing either. The last tab of a floating window is not this rule's:
  it moves its own window under either. `code_editor` and `workbook` say `window_edge`.
- **An app floats with the helper, one declaration of its dock, and every window drawn**
  (what `code_editor` and `workbook` do). It sets `dock_t::floating` and keeps one
  `dock_windows_t`, describing the three things a floating window is - the window (as its main
  one with a custom titlebar, held to the dock's own floor - never the main window's, whose floor
  carries its sidebar and rail), the swapchain it is claimed with (its main window's,
  so it is presented the same way) and the context (in the main context's group, on its graphics
  context). The helper makes them in that order and gives them back in the reverse, so `made` is
  only what the app does for a window of its own: its hit test, asked of **that** window's context,
  and its titlebar's height. `dock_windows_update` runs once an iteration before any window's frame;
  then the main window's frame, and each floating window's after it, one at a time. **The dockspace
  and every panel are one function** called from every window's frame - beside the sidebar in the
  main window, as the whole of a floating one, its bar the window's titlebar and the system buttons
  kept clear by the dock - since every window declares every panel and `begin_panel` answers true
  only where the panel stands. Every window is drawn: on the gpu each claimed window inside its own
  `begin_window` in one graphics frame, on the software backend each context presented. What is the
  window's own is asked of the window the frame is for: its titlebar's metrics and scale, and which
  panel holds its keyboard - **the document the keyboard is on is the focused window's**
  (`focused_panel` asked in every frame, the answer taken where `application::has_focus`), and an
  app's shortcuts are declared in every window's frame, a key going to the window that has the
  keyboard. **A panel is closed where `panel_shown` says so**, whatever closed it: a tab's close is an
  event, a floating window's close button - which the helper answers with `close_dock_window` - is
  not. And **a tab's menu is the app's**: the right click is `dock_event_t::context_menu`, the menu is
  opened at the pointer, and "Move into new window" and "Move back to main window" are `place_panel`
  with `floating` and with `centre` of the main space - the first not offered in a floating window of
  one panel, which already is one. A tab cannot be moved by the keyboard at all. What the
  user's hand alone can check - a tab torn across a real desktop, the system buttons clear of the
  tabs, a floating window full screen or on another display - is checked by hand.
- **What the drop shows depends on what it is.** A join or a split is a tinted, outlined rectangle
  over the region it would take. An insertion is a **line between two tabs** - the question a
  person is asking of a tab bar is "which side of that tab", and a wash over the whole strip
  answers a different one. The line and the drop are one decision (`_dock_tab_insertion` returns
  the index and the x together), so the indicator cannot promise a place the release does not
  take.
- **The bar's shape is the options', and every one of them is live**: `tab_bar_height` and a
  shorter `tab_height` leave the top of the bar clear (and draggable, with `titlebar`),
  `tab_corner_radius` rounds a tab's two top corners on both silhouettes, `tab_gap` sets one tab
  apart from the next - a rounded tab that touches its neighbour reads as a run rather than a
  button - and `tab_accent_line` is opt-in. With no gap and a rectangular silhouette a hairline
  separates two *unselected* neighbours, since both of them are otherwise just the recessed bar;
  it is drawn on a tab's **leading** edge, because x = 0 is the only coordinate a tab knows at
  declaration - its width is the solve's. A tab draws `panel_options_t::figures` before its label,
  from any baked set.
- **A bar below another is as tall as the app says** (`lower_tab_bar_height`). An app
  that runs its dock under a custom titlebar gives the top bar a titlebar's height, with its tabs
  on the bottom edge and room above them to drag the window by; a bar below another - a split into
  rows, at any depth - is no titlebar (it drags nothing), and with that headroom kept, the divider
  and the empty strip over its tabs, one color, read as one band too tall between a tab and the
  pane above it. So the lower bars have a height of their own, 0 meaning the top bar's. It is a
  number and not a rule because only the app knows what its `tab_bar_leading` and
  `tab_bar_trailing` controls need; `workbook` sets it to its tab height, 32, and `code_editor`
  to 34, two points of the bar's own ground above tabs of 32. **Where such a band meets the pane
  above it, it is edged in `chrome_border`**: one point along the top edge of a split into rows'
  divider - not the bar's top, which would stand the divider below the pane as a second rule
  inside the band - so a lower bar is edged as the top one is, that above and its bottom rule
  below, drawn by the one function that draws the bar's bottom rule and only where the preset sets
  the token. Not a split into columns, whose divider is a line between two panes and reads as one.
  The divider's hover and drag tint goes over it.
  **Which bars stand along the top edge is one definition, asked of the tree** (`_dock_along_top`:
  a leaf that is the second half of no split into rows): the solve asks it for a bar's height and
  the bar for its `window_drag`, so the bar that drags the window and the bar at the top's height
  cannot part. And **a bar's tabs are derived from that bar's own height** by one function - the
  tab's box and its corners, its silhouette and outline, its label's inset beside the slant, the
  rule between two tabs, the overflow control, and the strip a tab drag's insertion line spans over
  that bar.
- **What a tab draws its name in is the caller's**: `panel_options_t::tab_text_color` and
  `tab_face`, cached on the panel record with the label because a tab is drawn a frame before its
  panel is begun. The color covers the icon as well as the label - they read as one thing - and it
  wins outright over the selection's, because what an app says with it (provisional, unsaved,
  untracked) is about that tab and not about which tab is in front, which the tab's own fill
  already carries. The face is the half an editor marks a **preview tab** with, italic being what
  every editor uses for it; none of the three built-in faces is an italic cut, so an app hands it a
  `text::oblique_face` of the one the bar inherits - which is what `examples/code_editor` does.
- **A double click on a tab is reported and nothing more** (`dock_event_t::activated`). The dock has
  no opinion about what a second click means - an editor pins its provisional tab on it, another
  app maximises the region - and it is reported at all because a tab's element is the dockspace's
  own and an app has no way to ask about it. The first click of the pair still reports `selected`,
  which is the order a pin needs: the tab comes forward, then stays.
- **The selected tab's outline is the theme's**, not an option: when the preset sets
  `chrome_border` - the two light ones and Tiniri Dark, which is the token's whole job - the
  silhouette is stroked in it, open at the bottom into the content the way a browser tab is, and
  the bar's own rule is broken under the tab by its fill. On a light preset it is what separates a
  selected tab from the bar at all: the tab is filled with `background` and the bar is
  `background_recessed`, and those two are a handful of values apart there. A polyline rather than
  a border on the box, because a box's border has four sides and the fourth is the one that must
  not be there; inset half a device pixel, since an element that clips its children clips its own
  drawing too. Its width is last frame's, like the angled silhouette's fill.
- **A divider's drag is read where the ratio is decided**, at the top of `dockspace`, so a region
  follows the pointer on the frame it moves. Absolute travel over the extent the press began at,
  clamped by `minimum_size`. Its band is `divider_width` and it is grabbed over
  `DIVIDER_GRAB_WIDTH` (`item_options_t::hit_outset`), over the bars and the panels either side.
- **Which panel holds the keyboard is said on its tab**. A panel is an item that takes the
  keyboard - no tab stop, no ring - so a press on its ground gives it the keyboard; so does a press on
  anything in it that takes none, the core giving the keyboard to the nearest thing round a pressed
  item that takes one where it used to take it away; and so does a part that hands the keyboard to its
  own control at the end of its gesture - a tree's row and chevron, a table's heading, a grid's header,
  a code view's gutter and minimap. A click on a tab gives its panel the keyboard - at the click and
  never the press, so a tab drag and a spring move nothing - and an app that wants it on something in
  the panel asks on `dock_event_t::selected`, which a click on the tab already open says too; that
  later request wins. `focused_panel(builder, dock)` is the panel the keyboard is in, 0 where none, the
  same before the dockspace and after it, and counting that frame's own tab click. The open tab of
  every other leaf is drawn faded - its words in `text_muted`, its accent line and an app's own
  label color `DOCK_TAB_UNFOCUSED_FADE` of the way to its fill, the fill and the outline as they are -
  and every leaf's while the window is behind another, which `focused_panel` leaves out: a panel
  holds the keyboard with its window behind another, and a statusbar goes on saying which. "Else the
  last one that had it" is the app's: `code_editor`'s statusbar and `workbook`'s sheet keep their own.
  A panel's own element is `dock_panel_id(dock, panel)` - the door an app focuses it, reads its
  rectangle and scrolls it through, named by the dock and the panel and the same in whichever window
  shows the panel, so it takes no builder and folds no scope, where `tile_view_id`
  and `code_gutter_id` fold the one they are called in. It is the one definition: the dock declares
  its panels by it.
  A press on a panel's scrollbar track, a stepper, a property's reset or a tab's close mark takes no
  keyboard, and leaves the panel's tab faded.
- **Under `titlebar` only the bars along the dockspace's top edge drag the window**: a
  split into rows puts a bar in the middle of the window, which is no titlebar - its empty space
  moved the window under the very divider a person was reaching for. A leaf is along the top edge
  where its top is the root's, which the solve makes exact by copying it.
- **The tab silhouette**: a rectangular tab is its box's own fill and a radius on its two top
  corners, which costs no mask at all; an angled one is a path in the tab's own buffer. That path
  needs a width, and a width is the solve's - so an angled tab that has never been laid out draws
  its rectangular form for one frame. It is the second of the two places the dock is deliberately
  a frame behind.
- **The label cache on `dock_panel_t` stays**, and it is the first: the bar is declared before any
  of this frame's panels are, so a tab shows the label its panel gave last frame. A new panel's tab
  appears one frame after its content, and a panel that stops being submitted keeps its place in
  the tree while only its tab goes - which is what makes a conditional panel come back where it was.
- **Escape does not cancel a drag** here, unlike the imgui version: a chord is routed to the
  focused item and to the hot item's `hot_keys`, and a tab being dragged is neither. Releasing over
  nothing is the way out, and a drop that could change nothing is refused anyway.

**The code editor's document.** `ui::code_document_t` is the app's struct, the way `tree_t` and
`dock_t` are: the buffer, the carets and the undo in one `text::editor_t`, the language it is
bound to and that language's highlighter, the anchors that follow the text, and the folds.
`= {}` is an empty document and the first call gives it an allocator.

```cpp
ui::code_document_t document = {};
ui::load_code(&document, "shaders/ui.psl");        // by extension: language_psl, and its brackets and indent
ui::code_anchor_t breakpoint = ui::add_code_anchor(&document, offset);
ui::fold_code(&document, 12, true);                // the block that starts on line 12
if (ui::code_modified(document)) { ui::save_code(&document, "shaders/ui.psl"); }
ui::free_code(&document);
```

The view is separate on purpose, and **both are the app's**. The document is what every
view of a text shares: the text, the undo history, the anchors, the diagnostics, the language. A
`code_view_t` is what one view of it holds - its carets (a caret set of the document's editor), where
it is scrolled to, its find strip and go-to popup, its wrap and whitespace toggles, its navigation
stack: everything a person made in it. `code_editor(builder, id, &document, &view, options)` draws
it. So an app opens, saves and reloads a document with no view on screen, a headless test drives
one with no frame at all, and **one file shows in two panes** - each with its own carets, selection,
scroll and find, and typing in one moves the other's carets by the edit, at once, inside the
editing core (`docs/text.md`, caret sets).

```cpp
ui::code_view_t left = {}, right = {};                    // = {}: attached at its first code_editor
ui::code_editor(frame, "left", &document, &left, {});
ui::code_editor(frame, "right", &document, &right, {.wrap = true});
ui::free_code_view(&document, &right);                     // the app's, whenever it is done with it
```

- **A view outlives every frame it is not drawn in.** A tab switched away and back keeps its query,
  its toggles and its scroll; a view moved to another window keeps all of it, whether or not the
  windows share a store. What is **derived** from it for drawing - the laid-out lines, the row map,
  the occurrences, the bracket pair, the popups - stays in the window's state store under the
  view's id, goes with the element, and is rebuilt when it is missing: losing it costs a relayout,
  never a thing the person made. A view's serial tells that state which view it was built for, so a
  view freed and a new one drawn under its id in the same frame starts afresh.
- **The scroll is a line and a place in it** (`code_scroll_t { line, row, fraction, columns, offset }`: the
  row of a wrapped line, how much of it is above the top, the sideways scroll in digit advances, and
  the byte the top row begins at)
  - never points, so it holds through an edit above it, a zoom, a wrap toggled and a restart. The
  line is a mark the view owns at its first byte, moved by every edit as it is made, so a view hidden
  through ten thousand edits made in another is still at the same text. It is behind two doors:
`code_view_scroll(document, view)` answers the line from the mark, and
  `scroll_code_view(&document, &view, scroll)` places the mark at once for an attached view, else at
  its attach - so a read after a write answers what was written, an edit since has moved it, and the
  same line written again after edits moved the mark is where the view goes. Until then the line was
  a public field, which said the line as of the view's last frame while it was hidden and was both
  the app's way to scroll it and a value to read. The view puts the container where its place says
  every frame, after the map has taken the frame's edits; a container something else moved (the
  wheel, a thumb, a reveal, an eased leg) is the view's place from then on.
  `attach_code_view(&document, &view)` attaches its carets first, so a view's carets can be placed
  before its first frame.
  - **A scroll written after the carets were placed stands.** The view reveals its caret whenever the carets were put
    somewhere, but `scroll_code_view` takes the carets placed by then as seen. So an app that rewrites a document in
    place - the text written, the caret put back with `editor_set_selection`, then the scroll it read before - keeps
    the person's place, as a view record's restore always has. The rule holds in every window the view is drawn in.
  - **The last call wins**: a placement after the scroll is revealed, and `reveal_code_range` asked after it is where
    the view goes. The cost: a placement made while the view is hidden, followed by a scroll before it is shown, is
    never revealed. Place the caret after the scroll, or ask `reveal_code_range`, to bring it in.
- **What an app asks the view, and a range brought into view**. The view's geometry is the
  window's - the line map and the laid-out lines live in its store, and one view can be drawn in two windows - so the
  questions take the name the view was drawn under, in the scope it was drawn in, as `code_gutter_id` does, and answer
  **as of the last solve in that window**, `element_result`'s rule. `code_offset_rectangle(builder, id, document, view,
  offset, &rectangle)` is where a caret at the offset stands, in **the view element's own points from its top-left,
  scroll applied**: the space `floating_options_t::anchor_point` takes beside the view's element (`event.item.id`), as
  the grid's `grid_cell_rectangle` answers in its shell's. A line off screen answers, which a scroll synchronised by y
  needs; a line a fold hides does not, and nor does a text edited since the view was laid out. A line's y is the
  rectangle of its first byte. `code_visible_lines(builder, id, view, &first, &last)` are the lines at the top and the
  bottom rows. **`code_range_rectangles(builder, id, document, view, begin, end, out, capacity, &place)`** (B9) is
  where a byte range is drawn, for an app that anchors its own things to text: one rectangle per visual row piece -
  a wrapped line's rows each their own, a range across lines its first row from its start and its last to its end, a
  line's break alone a piece of no width at the line's end - a row tall, top to bottom, in the same space, **for the
  rows on screen alone**. `code_range_place_t { above, below, hidden }` says what has no rectangle: off the top, off
  the bottom, inside a fold. Its cost is the rows on screen whatever the range's length - a fold's hidden run is stepped
  over whole, a long line's byte-rows above or below the view are never laid out - and its count is snprintf's rule.
  A text edited since the solve answers 0, as `code_offset_rectangle` answers false. A view laid out nowhere in this window - not drawn here, or not yet - answers false, and asking creates
  nothing. The solve keeps what they read (`_code_geometry_t`), and the caret, the word under the pointer and the
  question place an offset through one function, so the three cannot disagree. A diff's synchronised scroll needs none
  of it: `code_view_scroll` from one view and `scroll_code_view` into the other. `reveal_code_range(&document, &view,
  begin, end, mode)` brings a range into view with the carets left where they are - `nearest`, `centre`, or
  `centre_if_outside`, which is what following an agent's edits wants, VS Code's three `revealRange`s. The request
  waits for the view's next frame with a viewport, so its range is **a mark the view owns**: an edit made in between
  moves it, a range an edit deleted reveals nothing, a second request replaces the first, and a view drawn nowhere
  keeps it until it is drawn.
- **A view is saved as a .pdoc record and read back**: `code_view_write(record,
  document, view)` (false, said, when an attribute's room was refused, that one left as it was)
  and `code_view_read(record, &document, &view)`, on a record whose type and name
  are the app's - every caret, the scroll, the folds, the find strip, the two toggles and the
  navigation stack, as positional rows in the form `graph_write` keeps (the header shows one). The
  writer reads the marks, so a hidden view is written where the edits put it, and changes nothing;
  written, read and written again it is the same bytes. The read is all or nothing - a key unknown,
  missing or twice, a newer `version`, or a value that does not read is refused with the line and
  the view as it was. Every place is a line and a byte column rather than an offset, and there is no
  hash of the whole text: over the same text a place is exact, and over a text edited since each
  thing restores by its own rule - a place clamped to the text and a caret snapped to a cluster by
  the editor, a navigation entry past the end dropped with the index moved down past it, and a fold
  made again only where its head and last lines still read as they did (an FNV-1a fingerprint of
  each) and the text gives that block there. A fold is never looked for elsewhere: a lone `{` line
  repeats down a file, and a wrong fold is worse than none. A fold whose block cannot be told yet -
  its provider has not published, or the highlighter has not reached it - is **held**, a range mark
  every edit moves, and judged by the same rule when the provider publishes or the highlighter
  arrives: a restart, which is what a saved view is for, comes before any analysis. **A drawn view
  brings its held folds in within a few frames, whether or not it is scrolled to them**: it drives
  the highlighter's frontier to the farthest line their walks need, on its `highlight_budget` and
  asking for frames while one is held, so a fold far below a view restored at the top does not
  open under the person's eyes and close mid-scroll; once none is held its target is its viewport's
  again and it asks for nothing. A fold held for a provider drives nothing - the publish brings it -
  and a hidden view drives nothing; its folds are judged when it is drawn. A block that has grown
  since it was saved is not the fold that was saved: once the frontier holds every line the saved
  block needs, a walk that needs more drops it. Holding costs nothing a keystroke can feel: nothing
  is judged while the provider is awaited, and a fold past the frontier is not looked at until the
  frontier reaches it. VS Code's
  folding memento (a checksum per range, judged without a search) and Zed's (fingerprints of the
  boundary lines) are the same idea; VS Code keeps no find query, and neither keeps a view's
  navigation stack. A read over a view already drawn is not a placement to reveal: its next frame
  goes where the record's scroll says, wherever its caret was saved, as VS Code restores the cursor
  and then the scroll over it; a caret placed after the read is revealed as any placement is.
- **A view is its document's.** Its first `code_editor` attaches it; handed another document it is
  refused with `error()` and draws nothing, never re-attached. `free_code_view(&document, &view)`
  detaches its carets and removes every mark the view owns; the document may be null once
  `free_code` has freed it, which took every view's carets with it.
- **A caret carried by another view's edit is not a reason to scroll.** A view reveals its caret
  when the set's **placed** version moved (`text::carets_placed_version`): a command of its own, or
  the app placing it. Another view typing in front of it moves the set's version and not that one,
  so the pane is left where it is - which the editing core knows, having moved the caret, and no
  view has to work out again.
- **A preedit outlives no keyboard.** The first frame a view is drawn after the keyboard left it -
  that one, or the one a hidden tab is shown again in - commits its IME composition, as a press
  does, so no view keeps a live preedit nothing is typing into.

- **A load never cuts.** `load_code` refuses a file past `text::BUFFER_MAXIMUM_LENGTH` (2^32 - 2
  bytes) from its size, before anything is read, with an error naming the size and the limit, and
  the document is as it was. It used to read the whole file and cast its length to the buffer's 32
  bits, so a file of 4 GiB or more became its length modulo 2^32 - which a save then wrote back.
- **A load borrows, a set copies.** `load_code` reads the file with the document's allocator and
  hands the bytes to the piece table *borrowed* (`editor_set_text(..., copy = false)`) - a large
  immutable original is what a piece table is for, and the document owns those bytes until the
  next load or `free_code`. `set_code_text` copies, because a caller's array may change behind
  the buffer. `save_code` streams the pieces straight into a save (`filesystem`'s `replace`),
  so the text of a file that never fitted in memory is never assembled to write it out - and
  the bytes are the buffer's own, endings included: a file that came in with `\r\n` goes out with
  them, and `insert_newline` writes that ending too. **A save keeps what the file is**: a script
  stays executable, a link stays a link with its target written, a file with two names is one file
  after it, and a crash leaves the whole old text or the whole new. It used to rename a new file
  over the old one, which kept none of that. `saved_mark` moves only on a save that succeeded. An
  editor asks `filesystem::interrupted_save` when it opens a file: a save made in place that a crash
  cut short left the old text there.
- **A file changed on disk is reloaded, not loaded again**. `reload_code(&document, path, options,
  &result)` reads, tells and refuses as `load_code` does - a binary unless `as_text`, a converted text past the limit -
  before anything is touched, then diffs the text as it stands against the file (`text::diff`, the buffer read in place)
  and writes only what differs through `text::editor_apply_diff`: **one undo step**, every view's carets and preedit,
  every anchor (a breakpoint, a bookmark), every fold, a view's top line and everything the sources and the provider hold
  mapped as for any command. Only a mark whose bytes all went is freed - `code_reload_t::marks_freed` says how many,
  `edits` how many edits were written. A reindenting formatter is white space edits, so nothing on its lines is lost.
  The encoding, the mark and the line ending are detected again; the language is kept; the indentation is the app's if
  it set it, else detected again; the provider's analysis is kept and placed through its bridge, never dropped.
  `saved_mark` moves to after the reload, so the document reads as the disk and undoing the reload reads as modified.
  A read-only view's document is reloaded all the same: read-only is about the person, not the file. `load_code` still
  replaces everything - a new file, not the same one changed.
- **A save never writes over a change it has not seen**. The document remembers the file as it last
  read or wrote it - at `load_code`, `reload_code`, an applied `code_reload` (typing carried included: the person
  merged) and every save; a conflicted reload leaves it, `set_code_text` forgets it - by the path, its place as
  `filesystem::canonical_path` names it (its directory's, joined with its name, for a file no longer there), the stamp of
  the descriptor read (`filesystem::file_stamp_t`, taken before the first byte) and a wyhash_64 of **the bytes on
  disk**: before any conversion, the mark included, and at a save over the encoded stream as written. A save to that
  place asks the file through `filesystem::commit`'s check, after the text is written and synced and just before it
  takes the path: identity, size and both times equal and the read not racy, saved; anything else, the disk is hashed -
  the same bytes (a touch, a chmod, another program's save of the same text) are saved over and remembered anew, other
  bytes or no file **refused**: false + `error()`, `code_save_t::conflict` `changed` or `deleted`, the file as it was,
  unless `code_save_options_t::overwrite_changed`, which saves over it or makes it again. Another place is a Save As and
  asks nothing. **Racy** is git's rule: a modification time within 2 s of the wall clock at the read, or after it,
  could be shared by a write in its own tick, so equal stamps prove nothing and the next save hashes the disk; a save's
  own stamp is racy always, so **every save after a save reads the file once** - microseconds for an ordinary file,
  15 ms at 100 MB. Exact on a local file system, whose times the kernel takes from the clock the wall clock reads; the
  hole is a file server whose clock is behind this machine's by more than 2 s. Both editors read decide by order -
  VS Code refuses only when the time moved forward and the size differs, Zed when the time is later - so a stamp set
  back is a silent overwrite in both. The `code_editor` example offers Overwrite, Reload and Cancel.
  **What is remembered has its rooms first**: the path's copy and its place are made before a load, a reload,
  a reload's apply or a save touches anything, so a refused room is a load, reload or save not made - false + `error()`,
  the document and the file as they were - and never a document that remembers no file, whose next save would ask the
  disk nothing. A place the room for which was refused is said so, never taken for "names nothing".
  **A file moved**: `code_file_moved(document, path)` tells the document its file is at `path` now - after
  the app's rename or `filesystem::move` - so the next save is a save in place there and asks, rather than a Save As
  that asks nothing. The place moves in every answer but `none` and `refused`, and a reload in flight is superseded;
  what is remembered follows only the file shown to be the one remembered (`followed`: identity, size and modification
  time equal and not racy, else the same bytes, hashed only where the size is the size remembered), and its stamp is
  taken then. `other_file` and `missing` keep the old file's stamp and hash, so the next save refuses `changed` or
  `deleted` and the person is asked - never a stamp taken from a file that was not checked.
- **The same reload on a worker**, for a file too large to read and diff in a frame:
  `begin_code_reload(&document, jobs, path, options)`, then `code_reload(&document, &result)` once a frame until it is
  not `running` - `applied`, `conflicted`, `refused` (`error()` says why) or `superseded`, each said once, then `none`.
  The begin copies the text and holds its version's bridge (`take_code_snapshot`'s idiom); **one job** reads, tells and
  converts the file and diffs the copy against it, touching nothing of the document's: it hands back through a record of
  its own under its own lock and count, never `run_on_main`, whose queue can be full - and a document freed, or a reload
  superseded, with the job in flight leaves the job to free the record as it ends. Finished, on the main thread, each of
  the file's edits is carried from the copy to now through the bridge, **untouched or not at all**
  (`text::bridge_map_untouched`: a byte of it deleted or anything written in it, its ends included): **typing anywhere
  the file changed makes the whole reload a conflict** and nothing is written - half a formatter's output is neither
  file - and typing elsewhere is carried. The app then offers Reload (`reload_code`: the file over the typing, which is
  one undo away) or Keep mine. Applied, it is `reload_code`'s one undo step and what the file says about the document;
  `saved_mark` moves to after the reload when nothing was typed since the begin; with typing carried no state of the
  history holds the file's text, and it is `CODE_NO_SAVED_STATE` - past every 32-bit undo mark - so every state, the
  reload undone and the typing undone too, reads modified until a save (VS Code's rule, `bufferSavedVersionId =
  undefined`). A newer begin lets the running one go unsaid;
  `set_code_text`, `load_code` and `reload_code` let it go and the next `code_reload` says `superseded`, as it does for a
  text set on the editor itself. A full jobs queue is false + `error()` with nothing begun - reload with `reload_code`
  there. The job allocates from the document's allocator on the worker, which must be thread-safe, as the default and a
  tracking allocator are. **The cost on the main thread is the copy**: at 1, 10 and 100 MB (11-byte lines) the begin
  takes 0.15, 0.7 and 8 ms, release, against `reload_code`'s 9, 167 and 1 800 ms. **The memory is the diff's**: about
  290 bytes a line over both sides while it runs, so 2.6 GB at 9 million lines (`reload_code` the same).
- **The indentation is the document's**, `code_document_t::indentation` -
  `text::indentation_t {tabs, width, tab_width}`, the editor's own - with `indentation_source` saying where it came from
  (`language`, `detected`, `app`). **One indentation drives every width**: what Tab and auto-indent insert,
  how wide a tab is drawn (the view's text style, and the minimap from it), the indent guides' step, and the
  columns folding by indentation counts a tab to. A level is apart from a tab, as EditorConfig keeps
  `indent_size` from `tab_width`: a GNU-style file indents by 2 and draws its tabs 8 wide, and with `tabs` a
  level is one tab. `load_code`, `set_code_text` and `set_code_language` detect it
  (`text::detect_indentation`, the buffer form for a language change, over the text as it stands, edits and
  all) under the language's - spaces of its indent string's length, tabs of `CODE_TAB_COLUMNS` for a string
  that begins with a tab, `CODE_TAB_COLUMNS` spaces for none - and take it only where the text said the kind:
  nothing indented, or as many lines one way as the other, is the language's kind and width. A tab-indented
  file's tab width is its language's, and follows a new one. `set_code_indentation` is the app's - an
  `.editorconfig`, a status bar's pick - kept across `set_code_language` and replaced by the next text; a
  width or tab width of 0 or past `CODE_MAXIMUM_INDENT_WIDTH` (16) is refused. The editor's indent string is
  the document's own bytes, never a string an app or a language lent it. It used to be the language's every
  time the options were applied, so an app's override lasted until the next load, text or language.
- **What a file is, at load and save**. `load_code` tells the file's encoding from its
  bytes (`text::detect_encoding`) and keeps it in `code_document_t::encoding`, with `bom` for whether it
  began with its encoding's mark; `save_code` writes both back, the mark first. **The mark is kept out of
  the text without a copy**: the buffer borrows the bytes after it, and the document keeps the whole
  allocation to free. **UTF-16 is converted** to UTF-8 at load - a copy, which the buffer then borrows -
  and the buffer's limit applies to the converted text, which can be half again the file's size; the
  line ending is told from the converted text. A save to UTF-16 streams each piece through one bounded
  scratch (`text::ENCODE_SLICE_BYTES` of UTF-8 at a time), the writer carrying a character across any
  cut. `code_load_t::replaced` says an unpaired surrogate became U+FFFD, which a save writes back as
  U+FFFD. **Nothing is changed without the app having said so**: a binary file is refused - false,
  `code_load_t::encoding` binary, and **nothing said**: an answer, not an error, so `error()` is as it was
  and nothing is logged; an app tells it from a read error by `encoding`, without parsing a string, and shows a pane
  that says so - and `code_load_options_t::as_text` opens its bytes as they are (VS Code's "open
  anyway"), `encoding` binary and no mark; a UTF-16 save of a byte that is no character is refused -
  the `replace` file closed without its commit, the file as it was, `code_save_t::unencodable` - and
  `code_save_options_t::replace_invalid` writes U+FFFD for each. UTF-8 and binary documents are written
  as they are and are never lossy. Every refusal comes before the document is touched: its text,
  language, encoding, mark, line ending, undo and views are as they were. `set_code_text` leaves
  `encoding` and `bom` as they are - a new text, the same file - and an app's "save with encoding" sets
  either before `save_code`.
- **The bytes a save would write, without a save** (`code_document_bytes`): the mark, the buffer's own endings and
  the encoding, appended to a caller's list by **the save's own encoder** - one loop that `save_code` sends to its
  file and this sends to the list, so the two never differ. It is what a blame of unsaved text hands git as
  `contents` (the work-tree form git cleans as it would the file), and what a hash of the would-be file reads. The
  room is had first - the mark and the buffer's length, twice it for UTF-16 - so the answer is all or nothing; a
  UTF-16 document's byte with no character refuses it as it refuses a save, unless `replace_invalid`. Whole, not
  streamed: git reads `--contents` whole before it blames, so a stream would spare one copy on this side and none
  in git (`ui_code_document_bytes`).
- **An anchor is a mark of the document's editor**: *two* things moved by two
  rules - a position, under the side its owner chose, so text typed at it leaves it in front, and
  the byte it was placed on, which reports itself gone when an edit removes it; the anchor is
  removed then, which is what a breakpoint on a deleted line does. One rule for both would have to
  choose and would be wrong about the other: a position that stayed put through an insertion would
  report its own text deleted the moment that insertion was undone. Every edit moves it before the
  command returns, so an anchor is never dropped for edits outrunning the journal, however many
  were made through `document.editor` with the document asked nothing. A stale handle is refused rather than naming whatever took its slot.
- **What a provider published is placed through a bridge**, not the journal: an
  answer is in bytes of the version it was computed at - the provider's to convert from its own
  lines, since it holds that text - and every version sent keeps its `text::bridge_t`, so an answer
  about any of the last
  `ui::ANALYSIS_VERSIONS_HELD` versions is placed through everything edited since, however much -
  never dropped for outrunning the journal. The placed forms are derived again once a version of
  the text (the first read after an edit) and once a publish, the diagnostics' count times two
  searches. `synchronise_code(&document)` places them between batches of a loop that edits through
  the editor. An edit made to `document.editor.buffer` behind the editor's back moves no bridge, as
  it moves no mark.
- **A fold is the view's, and a range, not a line count** (two views of one file fold
  apart). `fold_code(&document, &view, line, true)` finds the block that
  starts on that line - by the language's indentation where it says so, else by the brackets its
  highlighter reports, so a brace inside a string or a comment is not a brace - and keeps its two
  ends as a range mark the view owns, moved by every edit like every other mark - which is already
  "an edit that removed every byte it named drops it", so a fold whose text is deleted needs no rule
  of its own, and one edited down to a single line is let go the next time the view's folds are
  asked about. The head line and the last hidden line are derived from the ends rather than stored,
  and the per-line index the gutter and the row map ask (`code_folded`, `code_line_hidden`) is the
  view's too, since a headless caller asks it with no frame. A change of language lets every view's
  folds go - they were the old language's ranges - each the next time it is asked.
  `code_fold_at` and `code_fold_starts_at` stay the document's: they answer what the *text* says
  can be folded, which is no view's.
  The head line stays visible and so does the line a **closing bracket leads**: a `}` hidden under
  the `{` it belongs to reads as a block that lost its end, with whatever follows the block
  running straight on from the opening brace. A block opens on a line its brackets leave open,
  counted all the way along it: a pair the head line opens and closes is just a pair, so
  `if (x) {` and `void f() {` open their blocks, `a(b) { c(); }` opens none, and a closer with
  nothing open on the head - `} else {` - is the block above's. Only a line below the head ends the
  block, at the closer that brings it back to nothing open. The view marks the
  head line with an ellipsis, so the hidden lines read as hidden rather than missing. The forward walk is bounded by
  `ui::CODE_FOLD_SCAN_LINES`: it is the one cost here that is the
  block's length rather than the viewport's, and a block that has not closed inside the bound is
  not foldable rather than folded to it - `fold_code` returns false and hides nothing.

**A code block**. `code_block(builder, text, options)` draws code shown and not edited - a markdown
fence in a rendered view, a snippet in a help pane - in its language's colors, with no document, no highlighter, no
caret, no selection and no focus; a press is its scroll container's.

```cpp
ui::code_block(frame, fence_text, {.language = text::language_named(info, languages, count), .id = "fence",
                                   .key = fence_start, .version = document_version});
vector2_t taken = ui::code_block_size(frame, fence_text, {.id = "fence", .key = fence_start, .version = document_version});
```

- **One element** named by `id` and `key`, as wide as its parent gives it and as tall as its lines; it scrolls
  sideways where a line is wider, its scrollbar's room added below the lines then - by `scroll_track_shows`, the
  solver's own rule, asked of what the container said last frame.
- **Given the width it stands in** (`width`), its outer box is that wide and the room is decided now, from
  its widest line against the width - nothing read from the solve - so `code_block_size` with the same options answers
  the outer box's whole size, the size drawn: from the block's first frame, at a width that changed this frame, and for
  a row a rendered view measures before it is drawn. The one condition is the scope's, as for every `*_size` door. A
  positive width narrower than a cell is a narrow column and scrolls; a width negative or not finite is the caller's
  error, said where it first differs, and the block grows.
- **Always on the grid**: `face` {} is the builtin JetBrains Mono, never the scope's - inside prose the scope's face is
  the prose's - and a face that is not monospace is said once (a block and a face) and drawn in that default. A line's
  width is its cells - `grapheme_cells`, a tab to its stop of `tab_width` cells, a control character (a zero byte) none,
  as the code view draws it - so `code_block_size` answers without laying a line out. A sequence its face does not draw
  whole is wider on the grid than its cells, and the block's width counts cells.
- **Its own copy of the text**, kept in its state (while_declared) with each line's start and the lexer's entry state,
  threaded from 0 through every line once when the text changes - so a comment opened on line 1 colors line 3. The
  text handed in is read only during the call, never after: a caller may free it when `code_block` returns.
- **What is laid out is what is seen**: the canvas asks `box_t::placed`, where the solve has said this frame where the
  block stands, and lays out the lines inside its clip alone - a block in a long rendered view is clipped by that
  view's scroll container, and a fence of a hundred thousand lines costs the lines on screen.
- **The text's identity**: with `version` 0 the text is hashed every frame - the whole text handed, past the bounds too
  (wyhash, about 10 GB/s: 0.4 ms a frame for 4 MiB); a caller that knows when its text changes hands a nonzero `version` and the block takes its word - the same
  version is the same text, nothing hashed. A text whose length moved under one version is said once and the copy
  drawn: safe, and wrong; the version moves with the text.
- **Bounds**: a line is drawn, lexed and counted in the width over at most `text::TOKENIZE_LINE_BYTES` of its bytes,
  cut back to a grapheme's start, the rest of it a muted " N more bytes" at its end - one line may be a whole minified
  file, and would otherwise be laid out whole every frame it is seen; a line past the token bound lexes nothing for the
  lines below (its exit state its entry state, the editor's rule). Whole lines up to `CODE_BLOCK_MAXIMUM_LINES`
  (100 000) and `CODE_BLOCK_MAXIMUM_BYTES` (8 MiB) are kept, and the rest is one muted "N more lines", counted and never
  copied, lexed or laid out. A refused room is said: the block draws nothing that frame, its room kept, and asked again.
- **A selection the app owns**: the block has no caret, focus or keys; an app that selects across a page
  hands it `selected_begin` / `selected_end` and it draws the range - the theme's selection fill, or the inactive one by
  `selection_inactive`, the app's word for whose view has the keyboard - under its text by the grid's rule, inside its
  clip and moving with its sideways scroll, for the lines seen alone. A range is never trusted: clamped to the text, an
  end before its begin none, an offset inside a code point moved back to its start. `code_block_offset_at` answers the
  byte under a point - handed exactly as `pointer(builder)` answered it in the scope the block was declared in, a zoom
  included, so an app converts nothing - clamped outside the box (above the first line, below the last, left a line's
  first byte, right its shown end); on a cut line's " N more bytes" the line's true end, the bytes a copy takes; on the
  "N more lines" row the text's end. **A press on the text is the item's beneath**: the block declares no item and a box
  takes no press, so a rendered view's selection item declared under the block takes the press, the hover, the cursor
  and the drag there - and its edge scroll, walked from that item up, never takes the block. The block's own are its
  scrollbar and the wheel; anything declared after the block over its place (a box) is what lies deepest there, and
  takes the wheel from it.
- **Marks** (`code_block_options_t::marks`, a `code_block_mark_t { begin, end, paint, lines }` each): what the block
  paints under its text - a removed hunk's changed words, a changed line's ground - as the code view's washes and range
  styles do for its own text. `lines` washes every row the range touches across the block's whole shown width; else a
  band under the bytes, by the grid's rule as the selection is. Drawn in the order given, over the block's ground and
  **under the selection**, for the lines seen alone; copied for the frame and never trusted, as the selection is not;
  one reaching the "N more lines" row paints that row.
- **Padding** (`code_block_options_t::padding`): the block's own room round its lines, so a fence drawn as a
  card needs no box of its own round it - one would stop a changed line's ground short of the card's edge, put the
  sideways track under the last line inside the card, and cut the scrolled lines at the padding's inner edge. It is
  the outer scroll box's padding: the lines stand inside it, the clip is the box's own so the lines scroll through it to
  the edge, a `lines` mark runs through it to both edges, scrolled or not, and the track sits on the bottom edge over
  the bottom padding - the block grows only where the track is taller than that padding, so the track never covers a
  line. Given a `width`, the track is decided by the widest line against the width less the sides; `code_block_size`
  answers it either way (grown: the padding round the lines), and `code_block_offset_at` steps over it, a point in the
  padding the nearest line's, at the column under it. An edge negative or not finite is the caller's error: 0, said
  where it first differs.

**The code editor's view.** `code_editor(builder, id, &document, &view, options)` draws one view of a
document: rows of a file of any size, a gutter that holds still under a horizontal scroll, the
document's own syntax colors, several carets, folding, and two keymaps.

```cpp
ui::code_editor_event_t event = ui::code_editor(frame, "source", &document, &view,
                                                {.folding = true, .markers = breakpoints, .marker_count = count});
if (event.gutter_clicked) { toggle_breakpoint(event.gutter_clicked - 1); }
ui::text_muted(frame, ui::format(frame, "line %u, column %u", event.line, event.column));
```

- **The virtual container is the item** (`virtual_item`, the one core addition it forced).
  It holds the keyboard, the OS text input session and the pointer, and its rows are declared
  inside the solve from the viewport it is handed - so a view at the end of a million lines costs
  what a view of forty rows costs. The vertical and horizontal scrolling are the core's; the
  content's width is the widest line laid out so far, which is the only honest number a view that
  has never seen the rest of the file can give.
- **The gutter holds still** because its cells are absolute children at the viewport's own left
  edge, declared after the rows so they draw over what a horizontal scroll slides under them. Its
  width is arithmetic from the face - the digit count of the line count times the digit advance,
  plus the marker and fold columns - and never a width measured back from the solve, which is a
  frame old and would step sideways as a file passes a power of ten.
- **On the face's cells**: where the view's face is monospace its text style asks for the grid
  (`text_style_t::grid`, docs/text.md), so a CJK character or an emoji takes two columns and a combining mark none, and
  everything after them stays on the columns the indent guides, a press, the arrows' column and Alt's column of carets
  count in - with no column arithmetic in the view, since the paragraph's advances are the grid's. A face the scope
  names that is not monospace is laid out as text is anywhere else. The minimap counts the same columns with
  `text::grapheme_cells`, which needs no font; the statusbar's column stays graphemes.
- **One row height for every row**, from the face; the line map is a Fenwick tree over per-line
  row counts (0 for a folded line, n for a wrapped one) that the edit journal moves. A wrapped
  line's count is corrected from its paragraph in the frame it is laid out, which moves the rows
  below it in that same solve - the honest answer to wrapping a million lines, and what every
  editor that wraps does. The width it wraps at is what the gutter, the bar and the minimap leave
  of the viewport, and **a view narrowed until that is nothing still wraps**, as at a pixel: read
  as "0 = the lines do not wrap", it went back to one row a line at the width it was narrowest.
- **A line of any length is rows**: where the view does not wrap, a line longer than
  `CODE_ROW_BYTES` (1 024) is `ceil(length / 1 024)` rows - row k beginning at the first cluster boundary at or after
  k times the bound, found from the line's length and one cluster's read, never a walk of the line. **Each row is an
  element** (`"row"`, key `line + 1 + (row << 32)`; a short line's key is its own) laid out alone through the line
  cache's `text::cached_row`, and only the rows the viewport reaches are declared - a 5 MB line costs what is seen
  of it: a caret move 1 ms where it was 139-192, a press 1-4 ms where it was 144-214, the live memory 75 MB where it
  was 6.8 GB. The map counts every long line's rows **exactly from the first frame**, the lines longer than a row
  found from the buffer's own line-feed tables (`text::buffer_long_lines`), and an edit counts the lines it wrote.
  A hit test, a caret, a selection's parts, find's matches, the preedit, an offset's rectangle and the reveal work
  in the row's own paragraph, offset by its first byte; `widest` is the widest row's; a fold keeps its head line
  whole and its plate on the last row; a continuation row's gutter cell (`"wrap"`) carries the wrap mark where the
  number would be. **A cluster longer than a row** lies whole in the row it begins in, and the row after it is
  empty - the wrap mark alone. A short line is one row, the line, laid out by the same path as before.
  **A view keeps the row starts it found** (`CODE_ROW_STARTS`): a start inside a run of regional indicators
  is fixed by the run's parity from where the run begins, a walk back through the run - about 1 s a frame from the
  middle of a 5 MB line of flags. Kept per line, row and version, carried to a new version for every start before the
  first offset an edit touched; one not known is found back through one window (`CODE_ROW_START_WINDOW`), else forward
  from the nearest kept start below it, else - once - back through the run. That line's frame at rest is 0.3-2.8 ms.
  What else a frame reads at the caret and under the pointer is bounded alike: the word washed (63 bytes), the word
  hovered (1 024) and the column's anchor, kept while the caret stays within four anchor lengths of it.
  **Where the view wraps, a long line is still its byte-rows, each wrapped on its own**: its visual rows
  are their sum, kept in a Fenwick tree a long line the view has seen (`CODE_WRAP_TREES` of them, 4 bytes a byte-row:
  20 KB for 5 MB, the one farthest from the lines shown let go - a line laid out off screen, the caret's, takes the place of one nobody is looking at), seeded by the byte-row's bytes over the columns it
  wraps at and set exactly as each byte-row is laid out. The journal carries it: an edit before the line moves it, one
  inside seeds the byte-rows from the one before its own again, one that adds or takes a line ending in it lets it go.
  A resize seeds them again and lays nothing out that is not seen. **The scroll is held by the top row's byte**
  (`code_scroll_t::offset`, the view's top mark sitting there), not by its row: the rows above it are an estimate
  until laid out, and a correction above the top moves the container with the text, never the text on screen. 5 MB
  wrapped: 0.5-4.4 ms a frame at rest and a page down, a resize 0.3-4.4 ms.
  **The token bound** (`set_code_token_bound(&document, bytes)`, 20 000 by default, the document's for every
  view): a line is colored over its first bound bytes and drawn plain after, **a muted hairline where the color
  stops**, and the hover over the plain part says so in its first line ("Colored to its first N bytes: past them a
  line this long is drawn plain."); the line's exit state is its entry state, so a long line that opens a block
  comment does not color the lines after it. A keystroke on a line of 5 MB or 50 MB alike: 2-3 ms. **A change of
  the bound keeps every view's folds**: the folds by brackets that a line longer than the smaller of the two bounds
  could read otherwise - in [head, last + 1] for a provider's syntax layer, anywhere above last + 1 for the lexer,
  whose states chain - are judged again by the restore's rule, shown while they wait, and let go only where the text
  no longer gives the block they hide; folds by indentation or a provider's ranges are never touched. A block whose
  opening bracket lay past the old bound becomes foldable when it is raised, with no edit.
- **The keys are two tables looked up in order**: `text::default_keymap(true)` first, because a
  chord that edits is an edit, then the view's own `code_keymap_t` (folding, the toggles,
  find, go-to and the intelligence commands). Both are declared on the item
  only while it has the keyboard, and a command the options leave nothing to do is not declared at
  all - which is how Tab leaves a read-only view instead of being eaten by it.
- **An app's own keys go in the view's table** (`code_command_t::app`, with the app's number in
  `code_binding_t::app_command`): a row of them is declared like any, read-only or not, and its key
  is reported in `code_editor_event_t::app_command` in the frame it was pressed - and the view does
  nothing else with it. A letter types nothing (the core drops the text a consumed chord produced),
  Enter opens no line, Tab neither indents nor leaves the view. An app reading `chord_pressed`
  beside a focused view had its Enter and Tab do two things; a row in the view's table is one
  thing. **The first row with a chord is the binding**: where it is the app's it is looked up
  before the editing core's table, so an app's Enter is never an edit; where it is the view's own
  command, a later app row with that chord is never reached - an app taking a chord from the view
  puts its row first. Only the completion list's Up, Down, Enter, Tab and Escape come before it,
  while the list is open. `run_code_command` refuses `app`: only a binding carries the number.
- **The pointer** goes through the map to a row and through that row's paragraph to a byte: a
  press places the caret, a drag extends it, a double click takes the word and a triple the line
  (with the drag after each extending by that unit), Alt+drag makes a column of carets and
  Command+click adds one. The click counting, the drag and the modifiers are all the core's
  (`item_t::click_count`, `modifiers(builder)`), never the component's own clock or the OS's live
  state.
- **Reveal only when the caret moved** - by a key, by a press, or by the app moving it from
  outside - and never on a wheel or a thumb, which are the person's, **nor because the view gained
  the keyboard**. A click on the minimap, a gutter zone or a fold marker, Tab, the
  app's own `focus` and an app's tab switch give the view the keyboard and move no caret, so the
  view stays where the person left it; a caret placed while the view had no keyboard is revealed
  when the view is next drawn, by its placed version. Two behaviours changed with it: switching
  back to a file scrolled away from its caret keeps its scroll, and a find closed with Escape
  before it walked to a match leaves the view where it is.
- **The gutter's marks are the app's.** `code_marker_t` names a line or an anchor, an icon or
  nothing (a dot in the kind's color), and is declared every frame: a breakpoint list belongs to
  the debugger. The fold chevron is an item of its own, and what it does lands on the next frame,
  because the tree it changes is the one being solved around it.
- **The gutter has two zones and they answer different questions.** The **marker column** and the
  padding left of it are the app's: a press there is `gutter_clicked` and places no caret, which is
  what a breakpoint column is. The column is there whenever the app has a marker or the document has
  a diagnostic, and `marker_column` keeps it there with nothing in it - which an editor that toggles
  a breakpoint from the gutter asks for, or it has nowhere to press for its first one. Everything
  right of the column is the **line numbers**, and a press on one selects that line and goes on
  selecting by lines, exactly as a triple click in the text does and as every editor does; it
  reports no `gutter_clicked`. A gutter with `no_line_numbers` is the app's whole. The line numbers
  are not text, so the pointer over them is the **arrow** rather than the I-beam.
- **What a modifier does to a press**: **Alt toggles a caret** where it lands - added where there is
  none and taken away where there is one, which is what makes the first half usable, since a caret
  put somewhere by mistake is undone by the press that made it. The last caret is never removed:
  the editing core answers an empty set by putting one at offset 0, so removing it would silently
  send the caret to the top of the file. A drag from the press makes
  a column of them, one per row it crosses - the column begins when the *drag* does, since it
  replaces every caret with the run between the two points and a press that has not moved would
  take back the caret it just added. **Command (or Control) goes to definition** where the word
  under the pointer is underlined, and adds a caret where it is not, so the gesture never silently
  does nothing; the underline it asks about is last frame's, which is the one the person can see.
  A press that adds a caret **ends the gesture there**: left draggable it would run the ordinary
  selection drag on the next frame the button is down, and that replaces every caret with one.
- **The minimap is the strip down the far edge** (`code_editor_options_t::minimap`), off until
  `enabled` - a view without one is exactly the view there was, the rule the change bar already
  follows. It sits *beside* the scrollbar and not instead of it, because it is optional and a
  scroll control that comes and goes is worse than either; both scroll. Four things make it work.
  It draws **blocks, not text**: one rect per token run, since pyco base rasterises real outlines at
  the em it is given and a three-point em is mud. Its unit is the **line, not the row**, because a
  wrapped line's continuation rows would need the laid-out paragraph, which exists only for the
  lines the viewport is showing - but a long line the view cuts into rows is **a strip row a row**,
  each read only as far as the strip's columns reach and colored from the tokens the view's rows
  were cut from, plain where the view has not drawn one this version. It shows a **bounded window** - `strip height / line height`
  lines, whatever the file is - filled by stepping *rows* and not lines, since a hidden line has no
  rows and one lookup steps a whole folded run rather than one line of it at a time. And it has
  **two placements, which want opposite orderings**. A file that does not fit on the strip places
  the box first and derives the window from it: the box is a plain scrollbar over the document, the
  window is whatever puts the viewport's lines under it. The other way round the two disagree - a
  long file's window slides under the box by very nearly the amount the box would have moved, so
  the box hardly moves and a track press has no grab that reproduces its own jump. A file that
  *fits* on the strip is pinned at its first line and the box is placed on the lines it shows,
  because the file then occupies only the top of the strip and a box placed as a proportion of the
  strip's height sits over blank below the last line while the view is showing code. A press on the
  track goes to the **line pressed**, centred (a slider's track is an abstract range, a minimap's
  is a picture of the file); a press on the box picks it up where it was grabbed, and the grab is
  **not clamped to the box** - a track press leaves the pointer well outside it by construction.
  `opacity` below 1 makes the strip **float**: it takes no width out of the text, the code runs
  under it and it is drawn over at that alpha, the way the core's own scrollbar track is. One field
  says both, because transparency only means anything when there is something behind it and there
  is only something behind it when it floats. What covers the content's far edge has to be **got
  past**, though, so the content is that much wider and full scroll brings the longest line's tail
  clear of the strip - and a **wrapped** view reserves the width whatever the opacity says, since
  there is no axis to move wrapped text on and every line's tail would sit under the strip for
  ever. On top of the code go the marks: changes lead, diagnostics and find matches trail, a line
  with two diagnostics on it shows the **worst**, which is the rule the gutter's own mark follows,
  and **where the person is** is washed across - the lines a selection covers and the line each
  caret sits on with nothing selected, which on a picture of a file is one idea and not two. The
  view's own current-line wash is no answer there: it is four percent of white and would not
  survive a line two points tall. The box is drawn **last, over everything** - under the blocks it
  is interrupted wherever a line is dense, which reads as a ragged edge rather than a rectangle. A line the
  highlighter has not reached is drawn **plain**, one block per run of non-whitespace, exactly as a row past the
  frontier is: the chain is budgeted, and a strip blank beside code that is on screen is the opposite of what it
  is for. **The bytes no token covers are drawn in the text paint too**, as a row draws them: a plain document's
  every line, what a lexer has no kind for (`$` in psl), a long line's bytes past the token bound - the tokens
  in their colors with the gaps between them filled, never a block under a token.
- **The marks are on the scrollbar's track too, strip or no strip**, **where the view scrolls**. A file's
  find matches, an app's range marks, its changes and the provider's diagnostics are seen down the whole file at a
  glance: the strip pictures a window of a long file, so a change near its end was seen nowhere while the strip was
  on. A view whose text fits - a code field, a short file with no page past its end - shows all
  of it already, by the solver's own test for the track (`scroll_track_shows`), and its track room stays empty.
  - **One gathering for both**: the strip keeps a mark a line of its window, the track a mark a row of its own over the
    whole document, and every source is the same walk over the same lists. The selection is the strip's alone: on the
    track the core's thumb already says where the person is.
  - **Bounded by the track's height**: the document folds into rows of `CODE_TRACK_MARK` (2 points, whole device
    pixels), a row a mark, and each source is entered again by its own search past every row it marks - so ninety
    thousand matches cost the track's rows, never a rectangle or a step each (`ui_code_track_marks`).
  - **Where a line is along the scroll**: find's room and the line's first row over the content the core's thumb is a
    ratio of, so wraps, folds and sections count as they scroll, and a line's mark is beside the thumb's top when the
    line is at the view's. A hidden line's mark stands on its fold's line, where a person unfolds to see it.
  - A change in the track's leading half; a diagnostic, a find match or a range's mark in its trailing half, by the
    strip's precedence. The marks are a plain box at the track's place - the room the view reserves for it whether
    or not a thumb shows - and no item, so a press, a page and a grab on the track are the core's as before, and the
    thumb is drawn over them.
- **The scrollbar's column is opaque**: the view reserves it and wraps short of it, but an unwrapped long
  line, a selection, a line's wash and a find match ran on under it wherever no reserved strip clips the rows, and the
  core's track has no ground of its own - letters showed through the thumb and between the marks. A box of the
  editor's ground (`editor.background`, else `background`) at full alpha covers the column, strip or no strip, thumb or
  no thumb, declared after everything the view draws there and before the marks, the core's thumb over it. Nothing is
  hidden for good: the content is as wide as the text plus the column and the strip, so full sideways scroll brings a
  line's last glyph clear of it.
- **The gutter is a row of lanes, not a fixed set of columns.** `PADDING | markers | leading lanes
  | line numbers | folds | trailing lanes | change bar | PADDING`, and **one walk decides where
  every one of them is** - the width, the drawing and the press zones all read that answer. They
  used to measure the columns each for themselves, which is exactly how a provider's mark came out
  half in the padding beside the column reserved for it; a gutter that grows a fifth and a sixth
  column by hand repeats that once per column. A lane is per **line**, not per row, so a wrapped
  line carries one mark rather than one per visual row.
  - The **change bar** is the view's own lane, against the text where every editor puts it. What it
    draws is **change ranges a source published**: `code_change_range_t { begin,
    end, kind, paint }`, byte ranges of a version the source took (`take_code_snapshot`, or `take_code_version` for a source that needs no copy), sorted and
    apart, handed over with `publish_code_changes(&document, source, version, ranges, count)` and
    **read where they lie** until that source's next publish - so the array is the app's to keep -
    and placed through that version's bridge, so a diff computed on a worker a second behind the
    typing lands where its lines went, and an edit costs nothing per range. A range covers the lines
    its bytes are on; a removal is an **empty range at a line's start**, drawn as a **wedge at that
    line's top edge** and not a bar - what is gone sits *between* two lines, and a bar would claim
    the line below it was the thing that went. A list out of order, overlapping or past the
    version's text is refused and said. The ranges are the **document's**, so two views of one file
    show one diff, and a view lists the sources it draws (`code_editor_options_t::change_sources`):
    on a line two cover, **the first listed wins** - VS Code's primary provider, and a history mode
    is the view listing a session's source before git's. The gutter asks each of its lines and the
    minimap its window, each by a search of each source - never a walk of the list - which for five
    thousand ranges is a few hundredths of a millisecond a frame (`ui_code_change_capacity`). A
    range's paint is its own or, `{}`, its kind's `theme_t::editor.change_*`, which **every preset
    ships** - a green, a blue and a red of its own palette: the lane is there while a listed source
    is alive and something it could draw has a color - the theme's three or a paint the source
    published - so an editor with no source of changes draws no column of color for nothing, and
    the width does not move as a diff comes and goes. A theme that wants no lane sets them `{}`.
  - **A press on a change**: `code_editor_options_t::changes_interactive` makes
    each line the bar draws a mark on an item - the hover, the hand, the two buttons apart, and an id
    a popup anchors to (`code_gutter_id(builder, id, line, CODE_CHANGES_LANE)`) - reported as an app
    lane's is, `gutter_lane == CODE_CHANGES_LANE`. A line with no change declares nothing. Which change
    it is, `code_change_at(document, sources, count, line, &at)` answers as the bar draws it: its
    lines now, its kind, its paint and its source. A hunk's base lines then go in a **section** under
    it (`code_block` on the removed color's wash, with the version control's actions beside them) -
    `examples/design_system`'s gallery and `examples/code_editor` do it.
  - **Line numbers an app acts on** (a line menu, say): `code_editor_options_t::numbers_interactive` makes
    each number a zone on its line's first row - the hover, the hand, the digits underlined under the
    pointer (the face's own underline, so it is a point of the face at any scale), the right button and an
    id a popup anchors to (`code_gutter_id(builder, id, line, CODE_NUMBERS_LANE)`). The left press stays the
    view's, so one press is two gestures: let go before the core's drag threshold it is a **click**,
    reported in the release's frame as `gutter_clicked` with `gutter_lane == CODE_NUMBERS_LANE` and
    nothing selected at any frame; dragged past it, it selects by lines from the pressed line as a
    number's press always has, and reports nothing. **The click is the pressed line's**, wherever the
    pointer was let go - off every zone too - so a menu anchors to the pressed line's zone. Each click of
    a double or a triple is a click; a press with Shift, Option or Command selects the line at once, as
    without the option. An interactive app lane's words are underlined under the pointer as well, the
    standing ones (`run`) where the pointer is over them. Off, a number is no zone: the arrow, and a
    press selects its line.
  - **An app's fold heads** (a page of changes, say, which folds its files and hunks by writing its
    text again): `code_editor_options_t::fold_heads` / `fold_head_count`, each a `code_fold_head_t { line,
    folded }`.
    - **The chevrons:** the view gives those lines a chevron in its own folds column, right of the numbers.
      It is the same stroke, size and color as a document fold's, open or folded.
    - **The column:** it is there while `folding` is on or the list holds a head.
    - **A press:** each head is a zone as an interactive lane's is. It is reported in the press's frame as
      `gutter_clicked` / `gutter_right_clicked` / `gutter_hovered` with `gutter_lane == CODE_FOLDS_LANE`, and
      it anchors a popup through `code_gutter_id(builder, id, line, CODE_FOLDS_LANE)`.
    - **The view folds nothing for one:** the app acts on the press and says `folded` next frame.
    - **A line that is both a document fold's head and the app's** is the app's: its chevron, its state and
      its press. The fold commands still fold the document's block there.
    - **The list:** ascending by line, copied for the frame, and found per row by halving. Out of order,
      some head does not show, and none is ever out of range.
    - **A pinned band's `declare`** asks `code_pinned_fold_column(pinned, &x, &width)` where the column
      stands, in its `area`'s points, from the gutter's arithmetic. That puts a file head's chevron in the
      band where the lines' own chevrons stand.
  - **A diff made change ranges**: `make_code_changes(diff, allocator, &ranges,
    paint = {})` maps `text::diff(base, snapshot.text, ...)`'s hunks - no old lines `added`, no new
    lines `removed` (empty, at the start of the line after, or the text's end), any other `modified`,
    each over its new lines - pure, on the worker beside the diff, ready for `publish_code_changes`
    for the snapshot's version. A base read from elsewhere - git's version of the file - is decoded
    by `text::decode_text`, the rule `load_code` reads a file by, or a UTF-16 file's base marks
    every line. docs/git.md's "The gutter" is the recipe for git's two bases.
  - **A file's whole diff, unified**, is these pieces and nothing new: the new text in a `read_only`
    view; its change source fed by `make_code_changes`, for the bar and the minimap; a line wash
    (`code_line_wash_t`, the row's whole width) over each hunk's new lines in the added color; and
    each hunk's old lines **above** its place as a section of their row count holding a `code_block`
    of the base's bytes on the removed color (the hunk's last break is the row's own, so it is left
    out of the block). Find, folding, selection and copy are the view's. Staged against unstaged is
    the same page over two bases. `examples/design_system`'s **File diff** entry is the recipe.
  - **The words each side changed** come from the same diff: `text::diff_changes(diff, side, text, begin, end, ...)`
    over a hunk's range of each side. The new side's are a style source's ranges (`code_range_style_t::background`)
    on the view, the old side's the hunk's block's `marks`, offset to the block's own start.
  - **An app with only a hunk's lines** - git's `-`/`+` lines, with no whole old or new file, and one generated
    document holding every file's hunks (a page of changes) - diffs **each hunk alone**: its `-` lines joined as one
    old text, its `+` lines as one new text, `text::diff` of the two. Then `diff_changes` over each line's range of its
    own side's text, and each range moved by where that line stands - in the generated document for a `+` (or ` `)
    line, a style range there; in the block for a `-` line. A hunk past `text::DIFF_WORD_LINES` lines or
    `DIFF_WORD_BYTES` bytes a side is one edit, so every line of it comes back whole: a rewritten block, read as one.
  - An **app lane** is `code_gutter_lane_t`: a width, a side of the line numbers, and either a
    `draw` callback handed the lane's own rectangle or a `text` callback handed a line - which the
    view lays out **in its own face**, insets from both edges of the lane and truncates to what is
    left, so an app writing a blame column hands over a string and says nothing about text geometry
    at all. Its width is `width` in points, or **`characters`** - that many digits of the view's own
    face and the view's inset either side, as the view sizes its own numbers - so a lane of line
    numbers is never cut at another face, size or scale (at most `CODE_LANE_MAXIMUM_CHARACTERS`,
    64). `fill` is the column's own ground,
    under both: it is *data*, so nothing of the app's has to outlive the frame, which a `draw` that
    only filled a rectangle would need - and it is painted as the **column**, the gutter's whole
    height, where everything else about a lane is per line. A ground that stopped where the lines
    do would be a band down half an empty view, and it has to be chosen against the gutter's own
    ground (`editor.gutter`, which every preset sets halfway between the code's background and
    `background_recessed`) rather than taken from the palette, since several presets have another
    surface token on the values either side of it. `interactive` gives it a zone of its own,
    which is the same machinery the marker column uses: hover, cursor, the two buttons, and an id
    for `code_gutter_id(builder, id, line, lane)`. The side is the choice that matters: `leading`
    is beside the marker column, where an annotation column goes in most editors, and `trailing`
    is past the numbers **and their fold chevrons** - the chevron is the view's own control over
    the line the number names, so nothing the app adds goes between the pair. `text` is outside
    everything the view owns, the change bar **and the gutter's trailing padding** included, so the
    column touches the code: that padding is what holds the gutter's content off the text, and a
    lane inside it with a ground of the editor's own color leaves a strip that reads as a rule
    nobody drew. It is the side for a column meant to be a margin of the code, and it costs the
    change bar its place against the text.
  - **A lane's words over a run of lines stay in view** (`run`, sticky): blame names a commit once, on the first line
    of its run, and a name on a row that scrolls off the top is gone until the next run. With `run(user_data, line)`
    answering an earlier line of the run a line is in - the line above will do, so an app answers in one lookup however
    deep in a run - or the line itself exactly where a run begins, `text` of any line of a run gives the run's words,
    and is a run's - asked of a run's first line alone - and while
    a run covers the view's top (its first line above it or folded away, or its first row leaving the top with a wrapped
    line's rest in view) its words stand at the lane's top, one row tall, and its first line's own row draws none. The
    next run's first row, arriving within a row of the top, pushes them up by the overlap - the pinned band's rule, and
    they stand at the band's cover. A run with no words stands nothing. Only the words stand: `draw`, the zones and the
    hover stay each line's own, so a press or a hover on the standing words reports the line under them, not the run's
    first line. `run` is asked once a visible line a frame and a few times more - never along a run - so an app answers
    it from what it holds of the lines in view, in bounded time.
  - Only one lane can be reporting, since only one item can be hot - so there is one set of event
    fields and `gutter_lane` says which lane they are about (null for the marker column).
- **A wash marks the lines an app is pointing at** (`code_editor_options_t::washes`): a
  `code_line_wash_t` is a line (or an anchor), how many lines from there, and a paint over their
  whole rows. It is what makes a pane hanging under a line point at something, and it is equally
  a diff hunk's body, a merge conflict's half or the statement a debugger stopped on.
  - **Lines, not bytes.** Coloring *text* is the language seam's - a provider's tokens paint
    runs and its diagnostics underline them - and a second way to do that would be two
    answers to one question. What no seam covers is the row as a *place*, and that is this.
  - Drawn over the view's own current-line wash and **under** the selection, the find fills and
    the text: a selection must still read as selected, or the app would be overruling the person.
    Several washes on one line compose in declaration order, so a hint over a diff tint is both.
  - It covers **every visual row of a wrapped line** (a wash is about the line, not about a row
    of it) and **none of a section's** - a pane has its own ground - and it stops at the gutter,
    whose per-line color is a lane's `draw`.
  - **Unless `gutter`**: then the line's gutter cell is washed too, one bar from the view's left edge through the text
    for a row that must not be missed (a file's head) - every lane, the marker and folds columns, the change bar,
    and the room between the gutter and the first glyph. It is drawn on the gutter's ground and each lane's fill and
    **under** every lane's own `draw`, the number, the chevron and the marks, as tall as the line's text rows (a
    wrapped line's every one). The room is washed only where the row has not scrolled into it, so a glyph is never
    tinted and nothing is washed twice; the pinned band spans both, so the two meet without a seam. A selection reads
    over it as over any wash, and the current line's highlight composes with it as it does in the text
    (`ui_code_gutter_wash`).
  - A **paint**, not a theme token: what a tint means here is the app's (a suggestion, a conflict,
    a stopped statement), and a low alpha or a gradient is usually what reads over syntax color.
- **A range style marks the bytes an app is pointing at**: a word diff, the agent's
  latest edit, a plan check's underline, the statement a debugger stopped in. `code_style_range_t {
  begin, end, style }` with `code_range_style_t { background, box, underline, underline_paint,
  strikethrough, foreground, mark }`, published by a **source** with `publish_code_styles(&document, source, version,
  ranges, count)` - bytes of a version the source took, sorted and apart, read where they lie until
  its next publish of them, placed through the version's bridge so a word diff computed a second ago
  lands where its words went - and drawn by the views that list the source
  (`code_editor_options_t::style_sources`), composed in the order listed, the later over the earlier,
  as washes compose. The line washes stay: they are the row as a place; a range style is the text.
  - **The row has one ground list, in one order**: the current-line wash, the app's line
    washes, the app's range backgrounds, the selection, the word highlight, the find matches - then
    every box, an outline, after every fill so no fill hides it: an app's range box and the bracket
    pair's are the same kind of ground. A selection still reads as selected over anything an app
    paints, and a find match over a selection. Each row finds its ranges by a search of each source,
    so five thousand ranges cost a frame about a hundredth of a millisecond (`ui_code_range_capacity`).
  - The **lines** - an underline (straight, wavy or dotted) and a strike-through - are drawn with the
    text, in its runs, from the face's own metrics. **One underline a run**: a diagnostic's
    squiggle first - what is wrong with a name outranks anything said about it - then the
    Command-held word's link, the person's own gesture while it lasts, then the app's, the later
    source over the earlier. Two underlines are never drawn: they sit on the face's one underline
    line, where two read as a smudge rather than two statements. A **strike-through beside it**
    (`text_run_t::strikethrough_paint`): the style's, else a deprecated token's in the token's own
    color - so a deprecated name with a squiggle under it shows both.
  - A **foreground** is the glyphs' own color, over the token kind's, the later source's over the
    earlier: for a color no token kind means, such as a change list's status letter in its change
    color. The Command-held link keeps the link's color over it, a deprecated name's strike is drawn
    in it, and a disabled view draws its one dimmed paint, as it does for every token kind. `{}` leaves
    the syntax's color.
  - A **mark** puts the range on the minimap: its lines marked in the strip's trailing column, as the
    view's own find matches are, by the same arithmetic. The strip's window is entered by a search and
    only the lines it has room for are marked, so a hundred thousand ranges cost the lines in the
    window, never a rectangle each (`ui_code_range_marks`). It is for a results page's matches, seen over
    the whole strip and not only where the text is in view. On a line two sources mark, the later
    source's, and of one source's ranges on a line the first's; a diagnostic's mark and the view's own find over it.
    And on the scrollbar's track, strip or no strip, where the view scrolls. `{}` marks nothing.
- **Others' carets** (`code_editor_options_t::remote_carets`): where an agent last
  wrote, a collaborator's cursor. A `code_remote_caret_t { set, name, paint, show }` names a **caret
  set** of the document's editor (`text::attach_carets`), the app's to attach and detach, so every
  edit another set makes moves it as it moves the person's, and an edit made for it
  (`editor_replace(editor, set, ...)`) records it as the step's maker - undo for it is its own.
  `editor_replace` maps a set's carets rather than placing them, so the app places the caret where its
  edit landed itself. Declared every frame like the markers.
  - Its carets are drawn **steady**, focused or not - they never blink - in its paint, and its
    selections are a ground of the row at a share of that paint (`CODE_REMOTE_SELECTION_OPACITY`),
    over the app's range grounds and **under the person's own selection**, which another's must never
    hide.
  - Its **tag** - the name, in the view's face at `CODE_REMOTE_TAG_TEXT` of its size, on the paint -
    stands at the primary caret's top right, one box declared after the rows and the sections and
    before the gutter, so nothing the view declares later paints over it. **A tag never covers its own
    caret's row**, which is the text being edited: half a label above the row; on the first visible
    row, where that would be cut by the view's edge, mirrored to half a label below it; in a view one
    row tall, where neither fits, the side with more room. It is slid left to end where the text area
    does - less the scrollbar's track and the minimap - and never starts over the gutter (a tag wider
    than the text area starts at its left and is cut by the view's edge). **A tag says where the person
    is, at the nearest place on screen**: a caret scrolled off to the right is named at the right edge
    of its line, and a caret a fold hides on the fold's head row, at its start - with no caret bar
    there, since the caret's own row is hidden. Whether it shows is the app's (`show`): a tag shown for a while after the
    caret moved is the app's clock.
- **A section is rows on a line** (`code_editor_options_t::sections`), which is how an app puts a block of its own
  interface between two lines: a peek at a definition, the lines a diff says were removed, a suggestion with Accept
  and Cancel on it. The view places everything by rows, so a line's rows become `above + text + below` and nothing
  else changes - scrolling, the wheel, folding, the caret's y and the viewport's cost are what they were, and only the
  sections whose rows are on screen are declared. **A section's pane ends where the rows do**, short of
  the view's own track - and of a minimap's strip where there is one - so a view nested in it (a peek) draws its own
  track beside the outer view's, never on it.
  - Its rows are **not lines of the buffer**: the caret never enters one (a press on a pane's own space focuses the
    view and places nothing), a drag across one goes on selecting the lines either side, find never matches inside
    one, and `code_text()` never contains it. What is *in* one is the app's and may do anything app code may do - an
    Accept button applies an ordinary edit to the document, which journals, undoes in one step and moves every anchor,
    fold and section with it.
  - **The app states the height**, in points, rounded up to whole rows (`code_row_height` is that unit). There is no
    `fit`: rows are placed by arithmetic before anything in them is measured, and no solve has run that could answer.
    A pane that wants to fit its content reads its own solved height back with `element_result` and sets it next frame
    - and must not let that content depend on the height it was given, or the two oscillate.
  - `side` is `below` or `above`, and `above` anchors to the line **below** the gap: what a diff removed sits between
    two lines, and hanging it under the previous one puts it in the wrong place the moment something is inserted at
    the boundary - the same reason the change bar draws a removal as a wedge at a line's top edge.
  - `line` or an **anchor**, like a marker or a change. An anchor whose text an edit removed answers gone and the
    section goes with it, rather than being placed on whatever line has that number now.
  - The `declare` callback runs **inside the view's solve**, is handed the section with its `line` resolved (an
    anchored one has no line of its own to read), and gets a box that spans from the gutter's edge to the viewport's,
    pinned against a horizontal scroll and clipped. A control in it reports in that same frame, but the callback runs
    after the app's own frame code, so anything acted on outside it is written down and answered at the top of the
    next frame.
  - A section on a line a fold hides goes with it, and `reveal_code_section(&view, section)` scrolls one into
    view through the same door an app's "Peek" item uses - a section exists from the frame it is declared in, so one
    menu item can open and reveal it at once.
- **A band pinned at the view's top** (`code_editor_options_t::pinned`, a `code_pinned_t { heads, head_count, height,
  declare, user_data }`) is a list's sticky header for the text: which file the lines in view are of, on a page of
  many files' parts (a page of changes). `heads` are the lines a part begins at, ascending.
  - **True sticky.** While a head line has begun to leave the view's top, the band stands over the top `height`
    points and names it: the head is the last whose own text row's top is above the view's top edge. With none above
    it - the top of the file, where the head line shows itself - there is no band, `declare` is not called, and the
    text shows to the top. A head line seems to stick as it reaches the top.
  - **Decided in the solve**, by halving over that solve's rows, so the band names the lines under it in the frame
    the wheel moved them. A choice made from `code_visible_lines` would be the last solve's, a frame behind - and that
    frame shows while scrolling.
  - **The next head pushes it.** Its row less than `height` below the top moves the band's content up by the overlap,
    and the band ends at that row, its ground and its clip with it, so the next head line shows below the pushed
    content as a list's next sticky header does. At the top exactly it needs no band.
  - **A head that pins nothing** (`quiet`, parallel to `heads`; null, every head pins): a folded file, which has
    no lines under it. While a quiet head is the head above the top there is no band - `declare` is not called,
    `code_pinned_fold_column` is never asked, nothing is drawn and the text shows to the top - but it is still a head:
    as the next one it pushes the band before it up, and above the top it ends that band, so the file before a folded
    one never stays pinned across it. Two quiet heads in a row show nothing until a loud one's lines reach the top
    (`ui_code_pinned_quiet`).
  - **What it covers is constant**: whenever `height` > 0 the reveal's top edge, the caret kept in view, a centred
    jump and a page count the top `height` points as covered, drawn or not, so where a reveal lands never depends on
    this frame's band. At the top of the file a reveal lands where it always did. It takes no room above line 1: the
    text never moves for it.
  - It spans the gutter and the text, to where the text ends - the minimap and the scrollbar stay clear of it - on
    the editor's ground; find's widget stands over it, at its own place. `declare` runs inside the view's solve, as a
    section's does, with `head` the index in `heads` and `area` the band in its own space: a control declared there
    reports in that frame; the wheel over the band scrolls the view; a press on its bare ground places no caret and
    is the app's. A head past the last line is the last line; heads out of order give some head, never one out of
    range; `height` is at most the view's height less a row.
- **The app's zone is an item, one per visible line**, which is what makes a mark in the gutter a
  *control* rather than a picture. A mark itself cannot be one - it is drawn into a row's own render
  buffer and has no element - so the zone carries everything a control needs on its behalf: the
  hover (`gutter_hovered`, the line the pointer is in right now, which is how an action mark appears
  under the pointer and nowhere else - and `text_hovered` beside it for the text, the byte under the pointer plus one,
  never the nearest, which a hover of the app's own is about), the two buttons apart (`gutter_clicked` /
  `gutter_right_clicked`), the cursor, and an **id** - `code_gutter_id(builder, id, line)` - that a
  popup full of actions is anchored to with `open_popup_anchored`. The items live inside the view's
  solve, because only the solve knows which lines are on screen and where, but their results are
  read back through `interaction` from the resolve that ran at `begin`: all three report in the
  frame the press or the move happened, not the one after. Whether the zone is a control at all is
  the **app's** to say and nothing the view can know - a column there for a provider's diagnostics
  is a display - so `marker_column` is that answer, and it is what puts the hand over it.
  `examples/code_editor` is the worked shape: breakpoints and bookmarks in the column, a ghost dot
  on the hovered line, a left click toggling and a right click opening the menu against the line's
  own zone.
- **A selected line break shows itself.** A line whose newline is inside the selection draws a
  short block past its last glyph, so a blank line in the middle of a selection is visibly in it
  and the end of a line says whether the break was taken - the rule every editor follows, and the
  one thing about a multi-line selection its bands alone cannot say. The block is the text area's
  own (`_draw_text_bands`), which reads it off `line_t::hard_break`; a code view lays every line
  out as a paragraph of its own, so its paragraphs hold no newline at all and the row passes
  `ends_at_break` instead. Only the selection asks for it: a find match and a word highlight are
  ranges inside one line and a block past the end would be a promise about text that is not in
  them.
- **A folded block's mark opens it again on a double click.** The plate the "…" sits on is the
  whole of what stands for the hidden lines, so it is what a person aims at; the press asks
  `_code_fold_mark` for the same rectangle the row drew, and the unfold lands on the next frame
  like the chevron's.
- **A disabled view draws no colors** and takes no press; a read-only one keeps its selection,
  its motion and its clipboard, and draws no caret.
- **The word the caret is in is washed wherever else it appears** (`editor.word_highlight`, off
  with `no_word_highlight`). Whole-word and case-sensitive, because it is "the same word" and not
  a search; only where the run reads like a **name**, or a caret resting in `);` would wash every
  bracket in the file; and only in the view that **has the keyboard**, because the highlight says
  where you are and a caret in a view nobody is driving is not where anyone is. A selection counts
  when it is exactly one word - a wider one is a phrase, which is what the find strip is for.
  It is *lexical*, so a match inside a comment is a match: telling a local from a member of the
  same name is a question only a provider can answer, and no seam entry asks it yet.
- **The view's own toggles win over the caller's options - until the caller changes one.** Alt+Z
  and the whitespace chord are the person's, and they override `wrap` / `whitespace` for that view;
  but an option a settings pane or a toolbar flips while the view is open is obeyed the moment it
  moves, which is the rule every field applies to `read_only` and its cap. Without it one Alt+Z
  made an app's own "Wrap lines" setting dead for that view forever, silently, and only for the
  views somebody happened to press it in. `code_command_checked` answers what the next frame
  draws by the same function: an option changed since the view's last frame wins.

**Find, go to, and the navigation stack.** Find is the *view's*, not the document's - two views of
one file each have their own query - and everything it does to the text goes through the same
`apply` every other edit does.

- **The widget floats over the text**: a raised box at the view's top right,
  left of the minimap and the scrollbar, declared after the text so it paints over it and clipped with
  the view. The text does not move when it opens. It is compact - the small control size, about 360
  points at rest - and **never more than half the view's width** while that leaves its fields their
  120 points: the fields shrink from 180 first, and below their floor the widget hangs from the
  right edge, its leading end cut, so close stays inside. Row one: a chevron that shows or hides the
  replace row, the query with `Aa`, `ab` and `Sel` (find in selection) as toggles inside its trailing edge
  (`_field_decorations_t::toggles`, a field's own options), the count - as wide as "999 of 999+",
  so the arrows hold still - previous, next and close; row two, as wide: the replacement under the
  query, Replace and Replace all. What a replace all leaves is said in the count's place ("5
  replaced"). With no results the query's frame takes the danger border beside "No results". The
  tooltips name their keys through `chord_label`, from the view's own keymap.
- **The room above line 1.** While the widget is open the content holds its height and a margin above
  the text, so the first lines can be scrolled out from under it. The room is measured from the
  widget's last solve - it comes the frame after the opening, and follows the replace row shown or
  hidden - and the container's offset moves by what the room did, at once and never eased, so the
  text stands where it stood. A closing floors the offset at 0: only text scrolled into the room
  moves, to line 1 at the top. The view's scroll is kept in the text's points - the container's
  offset less the room, so the room is the negatives - and the view's line-and-fraction record
  leaves the room out, keeping beside it how far into the room the view stands. The core's thumb
  counts the room, being a ratio of the container's extent, and so does the minimap's box in a
  file the strip holds in part; in a file it holds whole, the box stands on the lines shown. A file
  shorter than the view with no page past its end is given the room's extent anyway, or the
  opening's offset would be clamped and the text would drop. **So while find is open a code view's
  container offset holds the widget's room above line 1: an app places a code view through its own
  doors - the view record's line and fraction (`scroll_code_view`), `reveal_code_range` - never by
  the raw offset.** `code_offset_rectangle` and `code_visible_lines` answer in the text's place, the
  room counted.
- **A match find walks to is never left under the widget**: Enter, a button and typing's follow
  reveal the match as any caret is revealed, and then, where its row meets the widget's rectangle
  across, scroll it to stand just below the widget - into the room where it is near the top.
- **What it asks runs at the next frame's top.** Next, previous, Replace, Replace all and Close are
  asked in the frame of the key or the press and run before the next frame measures anything - a
  match walked to and a replacement land where the map, the extent and the reveal see them, the road
  `run_code_command` takes. A jump lands one frame after its key, with that frame asked for. The
  toggles, the chevron and the fields' text are the view's own state and change at once.
- **Typing selects the nearest match** - a letter typed in the widget's field or a toggle pressed in
  it; an app writing `find.query` moves nothing - from an origin: the start of what was selected, or of the
  word the caret was in, when the strip opened - or when the person put the caret somewhere since.
  Each change of the query or a toggle selects the first match at or after it once the walk has
  reached past it, so a letter refines from there and never hops on; none past it wraps to the
  first, as Enter does, and none at all leaves the caret.

- **Find in selection** (`code_find_t::in_selection`): the matches only inside the range the
  primary selection held when it was turned on - every reader (the count, the wash, the minimap's
  marks, next and previous, Replace all) reads the one list, so the scope is only where the walk
  scans. The range is a mark the view owns: an edit moves it as it moves the text, typing inside it
  grows it, and a match must lie wholly inside. It is washed while the strip is open, a match's color
  at `CODE_FIND_SCOPE_OPACITY`, under the selection and the matches. **Opening find over a selection
  of more than one line turns it on**, scoped to that selection - several lines selected and Find
  pressed means "in here" - and seeds no query, which a query across a line break would not find;
  within a line find seeds as ever and the scope is left as it is. The `Sel` toggle, the
  `toggle_find_in_selection` command (Alt+Cmd+L on macOS, Alt+L elsewhere; with the strip shut it
  opens find scoped to the selection) and the app each turn it on or off; on, the range is taken
  again from the selection at the view's next frame. No selection, the strip closed or every byte
  of the range deleted turns it off, saying nothing. One range, the primary selection's.
- **The strip's question off the frame** (`code_find_question`, `code_find_in`, `code_find_question_free`): a
  `code_find_t`'s query with its case, whole word and pattern toggles, asked of a text no view holds - the Changes page's
  folded files, on a worker - by the walk's own rules, so its matches are the strip's for the same bytes:
  - `code_find_question(find, allocator, &question)` copies the query and compiles a pattern with the walk's flags. It is
    false for an empty query, and for a refused pattern with `question.reason` the strip's words. Find in selection is
    no part of it.
  - `code_find_in(question, &scratch, text, from, to, matches, capacity, &next)` writes the matches that begin in
    [from, to), at most `capacity`, as offsets of the whole text; `next` is where the next call goes on - the next
    window begins there, past a match that ran over the last one's end, never inside it. A match begun
    in the window is read whole past `to` within the text, so one call is the window and one match, and a large text is
    stepped window by window. A pattern searches in a scratch made for `question.pattern`, one a job.
  - Nothing past the text is read and no more than `capacity` written: the text is a stranger's.
- **The app's toggles and places** (the Changes page's folded files: matches the text does not hold):
  - `code_editor_options_t::find_toggles` / `find_toggle_count`: at most `CODE_FIND_APP_TOGGLES` (2) `field_toggle_t`s
    after the strip's four, the query widened by each. A press, or its `chord` typed while the query has the keyboard,
    is `code_editor_event_t::find_toggled`'s bit; the app owns the state and the view draws `on`. `FIELD_TOGGLES` is 6.
  - `find_places` / `find_place_count` (`code_find_place_t { offset, count }`, ascending), `find_places_key`,
    `find_places_complete` and `find_places_notice`: used while the key is the strip's question (`code_find_key`) and
    find in selection is off. The count counts them - on a match, every place before it - with "+" until they are
    complete, and the notice beside it. Next and previous stop at each place by every road (the strip's Enter and
    arrows, the find next and previous chords, the search with the strip shut), a match before a place at its own
    offset, round both ways. A stop at a place moves and selects nothing: `event.find_place` (its index + 1) and
    `find_place_forward` say it, and the app shows what is there and selects the match. **The view remembers the
    place** until the carets move, so the next step goes on from it. Typing's follow, replace and replace all pass the
    places by. A place past the text, out of order or counting nothing is passed over; counts are held to
    `MAXIMUM_FIND_MATCHES`. With no match and no place trusted, a step moves nothing. A search with the strip shut
    finds its place again by its offset in the frame it reaches it, and says that frame's index; a place gone from the
    list by then is searched past, to the next place that way in the new list. The notice is drawn to its first 160
    bytes, cut at a code point.
- **The query as a regular expression** (`code_find_t::regex`, `text::regex_compile`'s syntax):
  - **The toggles:** the `.*` toggle beside `Aa` and `ab`, or the `toggle_find_regex` command (Option+Command+R on
    macOS, Alt+R elsewhere, VS Code's chords), turns it on or off. It is remembered with the view, as match case is.
  - **Case and whole word** stay their own toggles, the compile's flags (`REGEX_IGNORE_CASE`, `REGEX_WHOLE_WORD`), so
    they mean the same with a pattern as without.
  - **The compile:** the query is compiled when it, case or whole word changes. A query is at most 255 bytes, and its
    compile is bounded by its own caps, so each keystroke compiles with no wait.
  - **A refused pattern** finds nothing. The strip shows the compile's words in the count's place, in the error's
    color, wider than a count by as much as three, beside the field's danger border.
  - **The walk is budgeted in the VM's steps:**
    - a frame spends `ui::FIND_BUDGET_STEPS` and a code point's work more, whatever the pattern and the text, counted from
      the steps the searches report;
    - a search that has not answered when the frame's steps are spent pauses there, its threads kept, and the next frame
      takes it up where it stopped (`text::regex_search_step`), so the walk over the text reads it once - no frame reads
      again what another's search read;
    - a match found, the next search begins at its end. The only text read twice is what lies past a match's end that
      its own search read trying to extend it, as RE2's find-all does;
    - an empty match (`^`, `x*`) is a match, and the walk steps a code point past it.
  - **After an edit:**
    - a pattern that can take a line feed (`regex_t::crosses_lines`: `\n`, `\s`, `(?s).`, a negated class) is walked
      again from the top, since a match above the edit may now end below it;
    - any other pattern keeps what lies above the first line the edit wrote, moved, and is walked again from there.
    - Either way it goes in the frame's steps: a paused search was of the text before, and is dropped.
  - **F3 with the strip shut** reads the same toggle, in searches of its own that pause and go on as the walk's do,
    never disturbing the walk's.
  - **Replace:**
    - Each match is searched again from its begin for its groups, and its bytes are copied.
    - `text::regex_expand` writes the replacement: `$1`, `${name}`, `$&`, `$$`, `\n`, `\t`, and the case escapes `\u`,
      `\l`, `\U`, `\L` and `\E` (its rules are text.md's). The strip has no rule of its own: expand is its only door.
    - Replace all measures every expansion first. Past `ui::REPLACE_ALL_BYTES` (64 MB) it writes nothing, and the
      strip says so in the count's place. Otherwise it is one undo step, as a literal's is.
- **The matches are byte ranges, kept rather than rebuilt.** A query is walked once,
  `ui::FIND_BUDGET_BYTES` at a time, so typing one into a large file settles over a few frames
  with the count growing as it goes (the strip says "27+" until the walk arrives). A budget finds
  the matches that **begin** in it, reaching a needle's length less one past its edge, and the next
  begins after the last it found: a match across a budget's edge is found once (the query is a
  literal, so that length is exact). After that an
  edit *moves* them: `map_range` through the journal drops a match an edit cut in half, and only
  the lines the edit wrote are searched again. Nothing walks the document in a frame.
- **The widget's two fields own their chords.** Enter and Shift+Enter walk the matches, Escape
  closes the widget and hands the keyboard back to the view (the tree's rename rule); in the
  replacement field Enter replaces the match. They are `reserved` on the editing element and
  handed back in `unhandled`, exactly as a combo field owns Up and Down - a single-line editor
  would otherwise commit and revert with them - and so are the keymap's own `find_next` and
  `find_previous` chords, which reach the query field that has the keyboard only that way.
- **Find next and previous** are F3 and Shift+F3, and on macOS Cmd+G and Shift+Cmd+G as well, where
  go to line is Control+G (Ctrl+G elsewhere). With the widget shut they search **the file** from the
  start of the selection - the last query, or one seeded from the caret's word - by `buffer_find`, one
  `FIND_BUDGET_BYTES` a frame and wrapping once, and select what they find: the walk's list covers
  what is drawn, and walked past it F3 wrapped to the first match on screen. An edit, a caret placed,
  a changed query or the widget opening drops a search still under way.
- **The matches are washed only while the strip is open**, in the text as on the minimap: closing it
  leaves no `find_match` ground behind, and F3 with the strip shut shows its match by selecting it.
  The query is kept, so opening the strip again lights the same matches.
- **The current match is derived, never kept**: the one under the view's primary
  selection, found by bisection, so it is right after any edit and after a walk rebuilt from
  nothing. With the caret on no match the count says "? of 27", as VS Code's does, until the caret is
  on one (the other was the next match after the caret, one line in `find.cpp`).
- **One door for the commands**: `run_code_command(&view, command)` runs any
  `code_command_t` - a Find item in a menu, a toolbar button, a command palette, a headless run -
  **through the chord's own path**: queued on the view, the app's own struct, in the order asked, and
  run at its next frame through the same gate and the same code a chord takes, so the two can never
  do different things and a jump is reported in that frame's event either way. The queue is bounded
  (`ui::CODE_COMMAND_QUEUE`); one past it is refused with `error()`, never dropped. A command the
  options leave nothing to do is answered and does nothing, as its chord would. What a menu shows
  for one is asked, not kept: `code_command_enabled(document, view, options, command)` is that gate
  answered from the document and the options, and `code_command_checked(view, options, command)` is
  true while `toggle_wrap` or `toggle_whitespace` is on in what the next frame draws - one function
  answers both it and the frame, and asking writes nothing. `reveal_code_section(&view, section)`
  and `reveal_code_range` stay doors of their own, since a command takes no arguments.
  `code_navigate_back` / `_forward` are the headless calls and report nothing; the commands report
  the step in the event.
- **Replace all is one undo step**: one proposal of every match, applied as one command for the
  view, which is also one move of every other view's carets.
- **Go to line** is a `panel` popup whose number field takes the keyboard and keeps it (a layer
  that closed on blur could hold no field at all); Enter moves the caret and pushes the place it
  left onto the navigation stack.
- **The navigation stack is the view's**: Back and Forward are a history of places, and a
  view is where a person is. Its entries are marks the view owns, so a jump whose target was edited
  away is skipped rather than landing somewhere else, and they go with the view. `push_code_navigation(&document,
  &view, offset)` is what a jump calls before it moves the caret; `code_navigate_back` /
  `code_navigate_forward` walk it, and going back from a place the stack does not name records that
  place first, so forward comes back to it.
- **Every jump is reported** - to a definition, a line, a bracket, a match, a diagnostic, or back and
  forward - as `code_editor_event_t::jumped` with `jump.from` and `jump.to`, so an app keeps a history
  across files from them; **Back or Forward with nothing left** in the view's stack is
  `navigate_past`, the app's to carry on with in the file the person was in before.
- **Bracket matching** walks the highlighter's tokens either way from the caret - a brace inside a
  string or a comment is not a brace - bounded by `ui::BRACKET_MATCH_LINES`, and boxes both
  characters in `bracket_match`. The caret between two brackets belongs to the one it has just
  passed, which is what it means after typing a closer. `go_to_bracket` jumps between the two and
  `select_to_bracket` selects the block they hold, brackets included.
  A language with **no tokenizer** has no lexer to ask, so its brackets - the matching, the bracket
  folds and the gutter's markers - are its provider's **syntax layer**'s spans of kind `bracket`,
  placed through that version's bridge. The syntax layer and not the semantic one,
  because a parser publishes every bracket of the file and a semantic layer is sparse, late and
  names none. Until that layer has published there are no brackets, and a restored bracket fold is
  held until it has; a brace typed since is not one until the provider says so; and these brackets
  do not wait for the highlighter's frontier, which is the lexer's reach. A language with a
  tokenizer keeps the lexer's, whatever its provider calls a brace.
- **Escape clears the secondary carets** and is declared only while there is more than one, so a
  view with a single caret lets Escape through to whatever is outside it - a dialog, a panel -
  exactly as an unedited field does.
- **The guides' level runs through a blank line**: a line with nothing on it takes the level of the
  next line that has one, or every blank line inside a block would break the guides that describe
  it. Whitespace marks are a dot per space and an arrow per tab, drawn from the paragraph's own
  cluster positions rather than from glyphs of the face.

**A language provider.** `ui::set_code_provider(&document, &provider)` attaches a
`text::language_provider_t` to a document; the seam itself, its two rules and the two built-in
providers are in `docs/text.md`. What the *view* does with it:

- **The editor runs the debounce and the acknowledgement.** Once a frame it calls `analyse_code`,
  which asks the provider when the text has settled for `analysis_delay` (0.3 s by default) and
  never again until the version it sent has been published. **The first look goes at once**:
  after a provider is set, and after the text is replaced whole by a load or a reload, the
  first request is sent in the frame that asks, so a document colored by its provider opens
  colored; the delay is for a change. `analyse_code(document, now, delay)`
  is public, so a headless caller and a test drive the same rule with no frames at all.
- **Diagnostics are byte ranges in the document**, placed from the version they were computed at
  through that version's bridge: they behave as marks do. **At a replacement's far edge** that is
  the caret's rule, not the journal's: a diagnostic just after a word replaced in one edit stays
  behind the new text, where a caret there goes, though the journal - an erase and then an
  insertion - would put it in front, under the new text's first character (`ui_code_diagnostics_bridged`
  shows both). One about a version that is no longer held is left out. `code_document_diagnostics(document, &list)` hands them back in
  the text's *current* bytes, for a problems panel to ask the buffer their line and column;
  `code_line_diagnostic(document, line, &out)` answers the worst one on a line, which is what the
  gutter draws. `next_diagnostic` / `previous_diagnostic` (F8, Shift+F8) walk them from the caret
  and wrap, pushing the navigation stack like every other jump.
- **A squiggle and the line's colors are one run.** `add_text` takes one list of runs and they may
  not overlap, so a colored word with a squiggle under it is a single `text_run_t` carrying a
  paint and a decoration - the row sweeps the boundaries of the lexer's tokens and the
  diagnostics' ranges together rather than drawing two passes. `error`, `warning` and
  `text_muted` are the three squiggle colors, and the gutter's marker column carries a triangle
  for an error and a square for a warning in the same three - one mark per line, saying the worst
  thing on it. That column is reserved for a document that has diagnostics whether or not the app
  declared markers of its own. `code_editor_options_t::no_diagnostics` turns the drawing off for
  one view without detaching the provider.
- **Color published by range**: a provider's `tokens(user_data, document, layer,
  &spans, &version)` hands over a layer's `text::token_span_t { begin, end, kind, modifiers }` -
  sorted, not overlapping, in bytes of the version it was computed for, a multi-line token one span -
  and the view reads the array **where it lies**, every frame, never copying it: it is valid until
  that layer's next publish, made on the main thread. Two layers, `syntax` and `semantic`, each with
  its own version and pace - a parser on a worker, a language server seconds behind - and **the
  row merges them per character**: the lexer's tokens, the syntax layer over them, the semantic
  over that, each span overriding exactly its own bytes and splitting a token it covers part of; a
  span of kind `plain` is no color of its own, so what is under it shows. The minimap reads the
  same merge, and a layer does not wait for the highlighter's frontier.
  - **Placed through a bridge** (`text::begin_bridge`): one is begun at every send to a provider
    with `tokens`, so a layer that answers for a version several sends ago is placed through
    everything typed since - exactly, and however many edits that was. The last
    `ui::ANALYSIS_VERSIONS_HELD` versions sent are held (sixteen: a send at most every
    `ANALYSIS_DELAY` while a person types, and a language server's semantic tokens a few seconds
    behind), a version's bridge is let go once every layer has published it or a later one, and an
    answer about a version older than the window is drawn as nothing - the next publish says it
    again. A layer's version acknowledges a send as the lists' do, so a fast syntax layer keeps the
    analyses going while the semantic one is still computing. A row finds its spans by a search
    and **searches past a deleted run** (`text::bridge_last_at`) rather than walking it: half a
    file deleted leaves its spans collapsed on one line, and that line costs what any other does
    (`ui_code_layers_capacity` reports both).
  - **The end rule**, VS Code's: text written exactly at a span's end, all word characters, after a
    span whose last character is one, is the span's until the next publish - so an identifier being
    typed keeps its color; `name.` and `name ` do not lend theirs.
  - `modifiers` (`text::TOKEN_MODIFIER_*`, LSP's standard set) ride on the placed tokens
    (`token_t::modifiers`): `deprecated` is drawn struck through in the token's own color;
    bold and italic for the others wait for faces and a layout that takes them.
- **A source is what computes from a version of the text and answers about it later**:
  git's diff, a session's history, a word diff, a checker. `add_code_source(&document)`
  gives one out and `remove_code_source` takes it back; `take_code_snapshot(&document, source,
  allocator, &snapshot)` hands it the version and a copy of the text - the source's, to give a worker,
  freed with `free_code_snapshot` - and holds that version's bridge to now. `publish_code_source`
  says which version its answers are about from then on and lets every older one go;
  `code_source_published` and `code_source_offset(document, source, version, offset, side, &out)`
  read it back, the second placing a byte of the snapshot where it is now. A source holds at most
  `ui::SOURCE_VERSIONS_HELD` versions (sixteen, the provider's window): one that takes without
  publishing loses its oldest, and what it says about that one is drawn as nothing. **What a source
  published is read where it lies until its next publish**, on the main thread - the token layers'
  contract. A version costs its bridge and nothing per range said about it, since the editor keeps
  one live map however many are held, so an edit costs nothing per range a source published. A text
  replaced whole ends every bridge; the source stays good. **The provider's sends are one source among
  them**: a send is a snapshot of the analysis's own source, bounded by `ANALYSIS_VERSIONS_HELD`, and
  let go by the release rule above. A handle by the anchors' rule: a removed source, or another
  document's, is refused. `take_code_version(&document, source, &version)` holds the version alone and copies nothing - for a
  source that reads the text as it is when it takes it, a session's record of what it touched, which
  publishes at every edit and must not copy the file each time; a snapshot's null allocator is the
  document's, as everywhere.
  What a source publishes is its change ranges (the change bar, below); range styles
  are still to come.
- **Fold ranges from a provider replace the language's own rule**, an empty set included: a
  provider that answers `fold_ranges` at all is the authority on where the blocks are. A range is
  kept as **bytes** - its first line's start to its last line's end - and placed through its
  version's bridge, so it behaves as a view's fold does: gone when wholly deleted, let go when left
  on one line, and a line written in front of its head is not taken into it (`map_line`, which
  moved them before, made that line the head).
- **The live questions** - hover, definition, completion, signature help - are asked at the caret
  unmapped through the acknowledged version's bridge (`text::bridge_unmap`, `exact` as above): a
  byte of the text the provider holds, which converts it to its own lines if it has any. A
  definition in this document (`location_t::offset`) is placed forward through the bridge of the
  version it answers for. Every answer is in bytes of its version, so the editor
  keeps no line table of any text it sent, only each version's bridge.
- **`code_document_diagnostics` hands bytes of the text as it is now**, sorted by `begin`; a panel
  that shows a line and a column asks the buffer - `buffer_line_of(buffer, begin)` and `begin -
  buffer_line_offset(buffer, line)` - as the `code_editor` and `design_system` examples do.

**The three layers a provider opens.** Each is a floating layer over the view, and none of them
takes the keyboard away from it.

- **Completion** is a `popup` that leaves the keyboard in the view - the combo field's rule, and
  the reason its rows are not tab stops. It opens on a trigger character from the language, on the
  **second identifier character typed in a row** (so it arrives without a chord), or on
  `trigger_completion` (its chord or `run_code_command`); it closes on Escape, on a space, on the caret
  moving behind where the word started, on focus leaving, and on an item being accepted. Up, Down,
  Page Up, Page Down, Enter and Tab are read off the view's keys *before* the text keymap sees
  them while it is open - which is what `_editing_options_t::reserved` is for a control inside a
  field, said for a view whose keys are two whole keymaps. The first row is chosen the frame the
  list opens, as in every editor, so Tab and Enter take it without a Down first; a list that is
  wanted but has nothing to show takes neither, so a view with one up still takes newlines and
  indents. The list is about one word on one line: it also closes when the caret leaves that
  line, on a press anywhere in the view, and Escape ends the typed run with it.
  Accepting is one transaction with the pair rule switched off: a completion ending in `(` must
  not have a `)` written after it, because the person did not type one.
- The items are the provider's for the caret plus, when the language asks
  (`language_t::words_from_document`), the identifiers of the lines around it - a window of
  `ui::COMPLETION_WORD_LINES`, never the document - scored by `text::fuzzy_score`
  (docs/text.md), which agrees with the combo field's matcher: a score and a match are the same question asked
  twice. A row is a colored square for the kind (the
  color that kind of token is *drawn* in, so the list and the code agree and no icon set is
  needed), the label with the matched characters in `accent`, and the detail muted.
- **Hover** is a `popup` anchored at the word that leaves the keyboard where it is, with the dwell measured against
  the **word** and not against `item_t::hover_time`: a pointer sliding along a line never breaks the item's run, so
  it would reach the delay for a word it has only just arrived at. The diagnostic on the word
  comes first and the provider's hover after it, because a squiggle is why a person is looking.
  **It may be entered** (B8): it stays open while the pointer is on its word or inside it - its text read, scrolled,
  a link pressed - and for `CODE_HOVER_LEAVE_SECONDS` (0.3) after the pointer left for anywhere else, which is the way
  from the word into it across the gap and the line under the word. Another word's popup takes over only when that
  word's own dwell is reached. Escape, a press outside it (the view's included) and typing close it, and one closed so
  stays closed while the pointer rests on its word. **Never over an open menu but its own**, as the tooltip it was
  (`layer_withheld_by_menu`): shut while one is open, back when it closes; signature help alike.
  `show_hover` (its chord or `run_code_command`) is the same layer anchored at the **caret**, which is what
  a keyboard-driven hover is and the only way a headless run pictures one; it ends at once when the caret leaves the
  word it shows or the document is edited (B8: a popup that takes the pointer is not left hanging over text the caret
  has left, nor about a word an edit may have changed). **A word longer than
  `CODE_POINTED_WORD_BYTES` (1 024) gets no hover and no link**: a run that long is data - base64,
  a minified blob, a line of flags - and it is read no further than the bound, every frame the pointer rests on it.
- With Command or Control held, the word under the pointer is underlined in `link` **only where
  `definition` answers for it** - an underline anywhere else is a promise the click cannot keep -
  and a press on it jumps. Where there is no underline the modifier keeps its other meaning, which
  is to toggle a caret, so the gesture never silently does nothing.

**The questions that answer with edits** (B4): four commands, each offered only where the provider has its entry and
the view is not read-only (`code_command_enabled`).
- **`format_document`** (Shift+Alt+F) and **`format_selection`** (no chord; the selection, or the caret's line).
  Nothing moves while it is asked. The person may type meanwhile: the answer is rebased over what was typed, or
  conflicts.
- **`rename_symbol`** (F2): `rename_range` is asked at the caret, and a field opens over the symbol with its name
  selected and the keyboard. Enter asks `rename`, and the field is read-only, beside "Renaming", until the answer.
  Escape, or a press elsewhere, leaves it.
- **`code_actions`** (Cmd+.): a menu at the caret. It holds one muted row, "Asking", until the provider answers, then
  the actions' titles, the preferred first, walked by the arrows. A chosen action's edits are applied, or the provider
  runs it (`run_action`).
- **A rename and the actions' menu are never open together.** Asking for one leaves the other first, so an action
  chosen can never take the place of a rename's outcome, and with it the edits in other files.
- **One undo step, or nothing.** An answer is rebased from its version and applied by `proposal_apply`. Text typed
  into a hunk's range since is a conflict, and nothing is written.
- **Asked every frame** with the arguments it was first asked with, until it answers or `CODE_QUESTION_SECONDS` (5)
  pass. The view asks for the frame that timeout falls in.
- **`code_editor_event_t::outcome`** says what happened, in the frame it happened: an `edit_outcome_t { question,
  status, conflict, elsewhere, elsewhere_count }`. `status` is `applied`, `conflicted`, `refused`, `timed_out` or
  `nothing`: nothing to rename there, or an action the provider runs. A rename's edits in other files are handed in
  `elsewhere` with `applied` alone, for the app to write; pyco base never writes a closed file. The app says the
  outcome in its status bar; pyco base shows nothing of it.
- **Go to definition** (`go_to_definition`, F12 or that press) moves the caret and reveals
  **centred** for a place in this document, pushing the navigation stack; a place in another file
  is reported as a jump with `jump.location.path` set and nothing moves, because a document is the
  app's and so is whatever holds them. F12 is also `description_t::inspector_shortcut`'s default
  and the core takes its own chord before any item sees one: the two defaults belong to two
  subsystems and the app owns both.
- **Signature help** is a `popup` above the caret that leaves the keyboard where it is, opened by a
  `signature_triggers` character or
  `trigger_signature`, asked again every frame the caret or the text moved, and closed the moment
  the answer is no - which is what "the caret left the call" is, said by the only side that knows
  where the call ends. **The active parameter's range is the provider's, and so outside bytes**:
  the view clamps each end to the signature's text and back to the start of
  the UTF-8 sequence it falls in, and a range empty after it, or whose end is not after its
  begin, lights nothing - a provider's bad range is never handed to the renderer as a run out of
  its text or out of order. A signature's columns are **bytes** of its UTF-8 text: a provider that
  counts in UTF-16, as a language server's protocol does by default, converts before it answers.
  Under the line, the active parameter's documentation and then the signature's own (`signature_t::documentation`,
  `parameter_documentation`).
- **The popups' content is the app's when it asks** (B8): `code_editor_options_t::popup`, a
  `code_popup_declare_t (user_data, builder, popup)`, declares what a provider answered - a hover's text, a signature's
  documentation - into the popup's own box, in the format the provider said it is (`text::markup_t`, `plain` or
  `markdown`: a language server's MarkupContent). pyco base never reads markdown: an app renders it, with
  `code_block` for its fences. The callback is handed a `code_popup_t { kind, hover, signature, width,
  maximum_height }`: the answer, the points across its content has (what a rendered view wraps at) and the points it
  shows before it scrolls. It runs inside `code_editor` with the view's builder, so a control in it reports in this
  frame, and what the app acts on outside it - a link pressed - it handles at the next frame's top, as a section's
  controls. **Returning false means nothing was declared**, and the view draws the text as plain paragraphs split at
  blank lines, which is also what it does with no callback. The view keeps what is its own: the anchor and the
  placement, the dwell, the problem under the word above the app's part, and the signature's line with its lit
  parameter. A popup is at most `CODE_POPUP_MAXIMUM_HEIGHT_EM` (24) ems tall and never more than half the window,
  and what is taller scrolls inside it, the core's wheel and track. **A provider's text is a stranger's**: a hover's
  text and each documentation are cut at `CODE_POPUP_DOCUMENTATION_BYTES` (16 KiB), back to the start of the UTF-8
  sequence the cut falls in, before anything lays them out or the callback is handed them. `code_popup_kind_t`
  will grow (a completion item's documentation, with its data): a `switch` over it has no `default`.

**The code field: the editor's second host.** `code_field(builder, label, text, capacity, options)`
is the same view inside the frame a text area uses, over a `char *` the caller owns - what a form,
a property row or a settings pane puts a snippet of code in.

- **Nothing is stripped.** The gutter and its line numbers stay (they are what make a code field a
  code field), and the find strip, go to line and the completion popup are all there: a provider
  given is a provider used. What a field has none of is the *chrome* an app draws around a
  document.
- **Two rules are the field's own and neither is an editor's.** Tab moves to the next control,
  because a field inside a form is one stop in the tab order - said as
  `code_editor_options_t::no_tab_indent`, which leaves the `indentation` option alone so what a newline
  keeps and what a bracket adds are unchanged. And Escape puts the text back, declared on a
  container item around the view and only while there is something to put back, so a chord the
  view has a use for (a completion list to close, several carets to drop) is still the view's.
- **The contract is the text area's exactly**: `activated` on focus, `changed` live, `committed`
  once on defocus when the text differs, `cancelled` on Escape. So `property_row`'s undo tracking
  and a form's snapshot work unchanged.
- **The document and its one view live in the state store** under the field's id with a release
  hook that frees both - the view holds a handle into the document's editor and no pointer, so the
  store's copy of the entry is safe - and they live
  there while the field is *idle* too - unlike a text field's editor, which exists only while the
  element has the keyboard. An idle code field is still highlighted, and highlighting means a
  buffer, a highlighter and a chain of per-line states. It is reloaded from the caller's array by
  hash when the caller changed it behind the field, with the caret put at the **end**.
- There is deliberately **no accessor for that document**. The store hands each writer a copy of an
  entry and applies it at `end`, so a second accessor would either be a second writer - the last
  one applied winning - or a pointer to the entry as it was a frame ago. An app that needs the
  document needs `code_editor`, where the document is the app's to begin with.

## Charts

`begin_chart` / `end_chart` and `begin_chart3` / `end_chart3`, thirteen marks in the plane and five
in space, over `ui::scale_t` and `ui::series_t`. They are components like every other one - built
on the public core, themed by `theme_t::chart`, inspectable, and available in the `nographics`
build, since a 3D chart here is projected on the CPU rather than rendered by `graphics`.

The whole of it is in **`docs/charts.md`**. The two things to know before reading any chart code:
a mark **records** and `end_chart` draws (so the fit is exact in the frame the data changed rather
than one later), and a chart is deliberately **not** a transform root (a transform root would scale
the line widths and the labels along with the data).

## Authoring controls

The controls a **content** tool is made of, as against the fields, grids and trees a tool's chrome
is made of. One idea carries all of them: *a function the app owns, edited on a canvas of handles,
previewed live.* The library owns the geometry, the gestures and the drawing; the app owns the
value and what it means: the curve, the histogram and the levels, and the gradient.

### The curve

A piecewise cubic `y(x)`: points sorted by x, each with a tangent handle per side and a **mode**
per side that says where that handle comes from. One type serves a tone curve, an easing, an
animation channel, a falloff and an envelope - what tells them apart is which modes the points are
in and which options the editor was given, not five types with five editors.

```cpp
ui::curve_t curve = {.allocator = allocator};
ui::curve_set_easing(&curve, ui::easing_kind_t::out_cubic);
float32_t y = ui::curve_evaluate(curve, 0.5f);
```

The value has **no builder and no context**, like `scale_t` and `grid_axis_t`: a tool with no
window bakes a 256-entry lookup table with it, and `pyco-base-tests` checks the whole of the
arithmetic headlessly. `= {}` is an empty curve that evaluates to 0; the allocator is taken on
first use, and `curve_free` gives the points back.

**The four modes.**

| mode | the handle it derives |
|---|---|
| `automatic` | the tangent of a monotone cubic through the neighbours (`pyco::monotone_slopes`, the same limiter the chart's `smooth` line draws with). It never overshoots into a value the points do not have, which is why a tone curve is every point `automatic` |
| `free` | where the person put it |
| `linear` | at the neighbour, a third of the span away: a straight segment on this side |
| `constant` | flat: the value holds until the next point and the step is *at* that point. `out_mode` only - on `in_mode` it reads as `linear`, because a step is a property of the segment that **leaves** a point |

`broken` turns the two sides independently; otherwise dragging one turns the other to stay
collinear, and their lengths stay their own. The first point's in-handle and the last point's
out-handle are the mirror of their other side - there is no neighbour to derive them from.

**Every curve is a function of x.** A handle's x is clamped into its own segment (`out.x` in
`[0, span]`, `in.x` in `[-span, 0]`), by the editor while it is being dragged and by the evaluation
when it is read, so a curve built in code, read from a file or produced by a bug is still
single-valued. That is what makes the x cubic monotone and x -> t one solve -
`pyco::bezier_parameter` in core, which `easing_evaluate` uses too: two numeric inversions of a
cubic agree only to the looser of their tolerances, and an easing and the curve drawn *of* that
easing that disagreed would be the library contradicting itself in one picture.

**`curve_evaluate` is O(points)** and `curve_bake` is the batch door. An `automatic` tangent is a
limiter sweep over the whole point list and not a function of a point's two neighbours, so a bake
sweeps once for every sample it writes - which is what the editor draws a pixel column at a time
with, and what an image adjustment's 256-entry table wants.

Extrapolation before the first point and after the last is `curve_extrapolation_t`: `constant`,
`linear` (the end segment's tangent continued), `loop` and `ping_pong`.

### The eases, both ways

`curve_set_easing` turns an `easing_t` into a curve. Every standard ease that **is** a cubic comes
out exact, because they all are cubics in disguise: `in_quad` is x², which a unit-square bezier
with control points (1/3, 0) and (2/3, 1/3) reproduces term for term. The three `in_out_*` kinds
are two cubics and not one - a polynomial that agrees with 2x² on half an interval *is* 2x², and
the other half is a different quadratic - so they come out as two segments meeting at (0.5, 0.5),
which is exact and is what the curve type is for. `out_elastic`, `out_bounce` and a `custom`
function are not cubics at all and come out **fitted**, with `fitted` saying so.

A fit places its `CURVE_FIT_POINTS` points where the error is worst rather than spreading them
evenly, which puts one on each of a bounce's cusps - a uniform ladder of the same size misses the
first peak by 0.073, which is a picture of a different curve.

`curve_easing` is the door the other way: an `easing_t` whose `custom` function evaluates the
curve over 0..1, mapped from the curve's own x domain. The curve must outlive the easing.
`examples/motion`'s last page is the worked shape - a `curve_editor` on the left and a dot moved by
`curve_easing` on the right, with nothing between them that knows a curve exists.

### The editor

```cpp
ui::curve_event_t edited = ui::curve_editor(frame, "Falloff", &curve,
                                            {.square = true, .lock_ends = true, .interactions = ui::CURVE_INTERACTIVE});
```

**The value is the caller's and the editor writes it in place** as a drag runs, reporting `changed`
every frame and `committed` at the release, exactly as a slider does. There is no copy inside the
component and no apply button: a control holding its own copy needs a second door for every
programmatic change, which is the trap a typed value's `known` rule (`_typed_value`) exists to avoid. An undo
step is the app's, taken at `committed`.

One item is the plot - focusable, a tab stop, holding the chords and the drag - and the points and
the tangent handles are **absolute child items** placed at this frame's projected positions. That
is why this is not built on `begin_chart` / `end_chart`: a chart fits its domain from its marks
inside `end_chart`, and a handle has to be an item *now*, at a place the domain already decides.
The editor shares the chart's arithmetic (`scale_linear`, `scale_ticks`, `scale_pan`, `scale_zoom`)
and never its frame.

The gestures:

| gesture | what |
|---|---|
| press on the line | adds a point there, selects it alone, and the **same press** goes on to drag it |
| press on a point | selects it (Shift toggles) and drags **every selected point** by the same delta |
| press on a tangent handle | drags it, x clamped into the segment; the other side follows collinearly unless `broken`. **Alt** breaks the point, and it stays broken |
| double click on a point | both sides back to `automatic` |
| drag on empty space | a box; the points it covers are selected at the release (Shift adds) |
| Delete / Backspace | removes the selected points |
| arrows | nudge by one snap step, or `CURVE_NUDGE` of the domain; Shift ×10 |
| Escape | during a drag: the snapshot back - to no points at all when the press added the first - with `cancelled`, and `changed` when that moved something; otherwise clears the selection. Declared **only while it has something to do**, like a field's, so an editor inside a dialog lets it through |
| Control / Super + A | selects every point |
| Space + drag, middle drag | pan, under `CURVE_PAN` |
| Control / Super + wheel, pinch | zoom about the pointer, under `CURVE_ZOOM`; a mouse's notch with no modifier under `CURVE_WHEEL_ZOOM`, and only a notch - a trackpad's two-finger swipe, which arrives as the wheel, goes on to whatever scrolls behind the editor |
| Home, double click on empty space | the domain back, under `CURVE_RESET` |
| right click | reported by the item, so an app opens its own `begin_context_menu` over `curve_editor_set_tangent` |

`lock_ends` holds the first and last points on the domain's x edges (they still move in y): a tone
curve, an easing. `lock_x` fixes the shape of a lookup table - no point moves in x and none is
added or removed. `snap` lands a point on a grid while Shift is **not** held.

Three rules worth knowing before reading the drawing. The plot is inset by `CURVE_PLOT_MARGIN` all
round, because a curve's first and last points stand on the domain's own edges and with no margin
their marks are half outside the element - drawn clipped and outside what the hit test answers for,
which makes the two most-dragged points of a tone curve impossible to grab. A point's mark and its
hit box come from **one function** (`_authoring_handle_box`), the `_grid_fill_handle_box` rule: a
target the eye can see and the pointer cannot hit is worse than no target. And a selected point and
an unselected one **swap fill and outline** rather than differing only in color, because the
curve's color is the caller's and on two of the six presets `theme_t::selection` *is* `accent`
exactly - a selected point with no ring is then the same color as the line it sits on.

**A drag lives while its own item is held.** The core can let go of a gesture with no release -
the window loses focus, the input queue overflows - and a drag that went on believing it ran read a
travel of 0 every frame after, which put its points back where the press began and undid every
nudge on the frame after it. A frame where the holding item is neither held nor released ends the
drag as a release would: the points where it left them, `committed` once if they moved, a band
dropped. And a drag is measured from the snapshot its press took, so **a press that cannot take one
begins nothing** - including the point a press on the line would have added, whose origin is where
the add put it and never where the last frame left it. A snapshot **of nothing** is a snapshot: the
first point pressed into an empty curve is taken back to none by Escape. The snapshot says outright
that one was taken, because a zeroed snapshot is none - and "nothing was taken" and "nothing is what
was taken" are two answers, the second of which a cancel has to be able to put back.

**`committed` is an edit.** A gesture says it once, and only when the points are not the ones its
press found - asked of the snapshot before it is given back. A press and a release that went nowhere
selected a point and edited nothing, and an undo step for nothing is one a person has to press Undo
through to reach the one they wanted. A double click that puts a point's `free` sides back to
`automatic` is reported with the release of its second press, which began a drag of its own: that
drag's end, in the same frame, finds the value moved and says `committed` - and a double click on a
point that was already automatic moves nothing and says nothing, where the reset used to say
`committed` whatever it found.

`curve_editor_selection` reads back what the editor holds - this frame's selection when called
after `curve_editor`, last frame's before it - `curve_editor_select` asks for one,
taken in the frame when asked before the editor's declaration, and `curve_editor_set_tangent`
puts a mode on the selected points' sides - what a context menu row or a toolbar button calls.

### The field

`curve_field` is the compact form and follows `color_field` exactly: a field frame whose leading
zone is a **thumbnail** of the curve and whose value slot says the point count and the domain. The
zone is the door and there is no chevron - a second mark into the same layer only takes width from
the value, and the thing a person aims at is the picture of what is being chosen. The layer does
not close on blur, which is what lets the editor inside it be focusable; Escape closes it, after
the editor has had its chance at the key. `activated` and `deactivated` are **the layer opening and
closing, once each however it happened** - the thumbnail, Escape, a press outside, a close from
inside, or an app's own `open()` or `close()` under the field's layer id. The field keeps whether the
layer was open at its last report and compares it with `is_open` every frame, which is the one
question all of those answer; listing the ways a layer can close is a list with an omission in it,
and the first cut's said `deactivated` from a branch nothing could reach.

### A curve in a document

One attribute holding a block: a header row of the domain and the two extrapolations, then one row
per point - `| x y in.x in.y out.x out.y in_mode out_mode broken`. Through the document module's
own readers and writers, as every custom type is, so a curve inside a scene file carries that
file's line numbers in its error messages.

```cpp
ui::curve_write(&writer, curve);                 // into a document::writer_t
ui::curve_read(&reader, &curve);                 // replaces the curve's points
```

A read that fails part way leaves the caller's curve alone rather than half-replacing it, and rows
go in through `curve_add`, so a file may hold them in any order and may not produce a curve that is
not a function of x.

### The histogram

Where an image's values are, per channel. `histogram_t` is bins of counts, `channels` rows of
`bins` each, with each channel's tallest bin and its total kept beside the counts so a view scales
without a pass, and a `version` that moves on every add and clear. It is a value like the curve -
no builder, no context - so `pyco-base-tests` checks the binning headlessly; `= {}` is empty,
`histogram_init` sizes it and `histogram_free` gives it back.

```cpp
ui::histogram_t histogram = {};
ui::histogram_init(&histogram, allocator, 256, ui::HISTOGRAM_IMAGE_CHANNELS);
ui::histogram_add_image(&histogram, image, {}, jobs); // the five channels, on the workers
uint32_t black = ui::histogram_percentile(histogram, (uint32_t)ui::histogram_channel_t::luminance, 0.001);
```

Two doors fill it. `histogram_add` counts any array through the charts' `channel_t` into the bins
over `[minimum, maximum]` - an app's own struct is read in place, and a sample outside the range
lands in an end bin rather than being lost, an infinity included. A NaN is no sample and is skipped,
as a chart leaves a gap for one; turning it into a bin index is undefined, and on x86 that is a
write far outside the counts. `histogram_add_image` and `histogram_add_surface` count
an RGBA8 image into the five `histogram_channel_t` rows, where **luminance** is Rec. 709 luma of the
sRGB-encoded channels, which is what every image tool's composite histogram shows. A region gives a
selection's histogram, and anything but 256 bins and five channels is refused.

**On the workers when an app has them.** Handed a `jobs::context_t`, the rows are split across
`parallel_for` in batches of `HISTOGRAM_ROWS_PER_JOB`, each batch counting into **a partial on its
own stack** that is merged into the histogram under a lock - once a batch, not once a pixel. The
partial is the *batch's* and not the worker's: `worker_index` is 0 for every thread that is not
one of the pool's own workers - the caller helping while it waits, another pool's worker helping
this queue - so a partial per worker index could be counted into by two threads at once, where a
batch is only ever one thread's. It also allocates nothing, however tall the image. An image of
fewer than two batches of rows is counted on the calling thread, which is where it is cheaper.
Serial and parallel give the same counts, and a case under the `tsan` preset says so.

`histogram_percentile` is the bin at and below which a fraction of a channel's samples lie - the
black and white points `levels_auto` clips at, and a percentile read-out.

**The view.** `histogram_view` draws the channels its `HISTOGRAM_*` bits name, and several are
**overlaid** at `HISTOGRAM_OVERLAY_OPACITY` each, in the order red, green, blue, luminance, alpha, so
where two cross reads as a mix, as an image tool's does. One channel alone is drawn whole - the
overlay's opacity exists for the crossing, and a single channel faded for no reason is only a
fainter picture. Every drawn channel is scaled against **one** y - which bin sets it is said below,
and a log view scales `log(count + 1)`, so an empty bin is still empty - because an overlay on three
scales would say three things about one height; `logarithmic` is what makes a sparse channel visible beside
a dense one. `clipping` lights a mark at either end whose bin holds more than
`HISTOGRAM_CLIP_FRACTION` of a channel's samples, which is "there is detail past the end of the
range" said as a number; `readout` makes the strip an item and puts the bin under the pointer in a
plate with the count of **every** drawn channel in it, each named by its initial when there is more
than one (`131  R 393  G 210  B 88`) - one unnamed number over an overlay would be whichever channel
happened to be drawn first.

Each channel is **one `add_ribbon`** - the bins' tops over the baseline, one quad record a bin
with the sides the quads share drawn hard, so a translucent overlay has no seam at any bin - and
**never `add_path`**. A path is cached in the atlas under its geometry, and a histogram being
re-binned under a drag is a new shape every frame: the first cut drew it as a path, so a live
result histogram took a new atlas entry every frame it changed, until the atlas was full and every
glyph after it had no slot. A linear view scales to the **tallest interior bin** - the two end bins
are where a clipped image piles up, and one of them setting the scale flattens everything else -
and a heavy end reaches the top and stops, which its clipping mark says; a log view keeps the
tallest overall, since the log already keeps a spike from flattening the rest, and so does an image
with nothing between its ends - a mask of black and white - which has no interior to scale to. The
view takes **no label**, being a picture and not a control, so two in one scope are told apart by
`key` as two rows are - one key twice is a `duplicate_id`, not a silent mix-up.

### Levels

Input black, gamma and white; output black and white - the control every image tool puts under a
histogram. It reports **a mapping the app applies** and never touches an image, which is what lets
the same five numbers drive a CPU adjustment, a shader's lookup table and three thumbnails at three
sizes without the control knowing any of them exist.

```cpp
ui::levels_event_t edited = ui::levels(frame, "Levels", &value, {.histogram = &histogram});
if (edited.changed)
{
    uint8_t table[256];
    ui::levels_bake(value, 0, table); // red: the master first, then red's own
}
```

`levels_t` is the five numbers in 0..1 of the channel's range, and `= {}` is the identity - a white
of 0 reads as 1 and a gamma of 0 reads as 1, one rule each. `levels_value_t` is a master over the
composite and one `levels_t` per RGB channel, as Photoshop's dialog is. `levels_apply` is one value
through the five, the closed form `pow((v - black) / (white - black), 1 / gamma) * (out_white -
out_black) + out_black` clamped; `levels_bake` is the 256-entry table an adjustment reads, and it
composes **master then the channel's own**, which is how the two compose in every image tool - the
master is the curve a person reaches for first and a channel is a correction on top of what it
already did. `levels_auto` sets black and white from the histogram's percentiles at `clip` of the
samples at each end (Photoshop's default is 0.1 %) and leaves gamma and the output pair alone: Auto
is about where the data *is*, and a midtone somebody set is not something they asked to lose.

The control is a column: the channel dropdown and Auto; the histogram of the channel on show, with
the **three input handles** on a track under it; three number fields; and the output ramp with its
two handles and two fields. The rules:

- **The handles and the fields are two doors on one number.** A field shows 0..255 because that is
  what an image tool shows and what a person types; the value underneath stays 0..1. Black and white
  stop `LEVELS_MINIMUM_GAP` short of each other - one step of the fields' own scale - so the two
  doors can never disagree about whether the two ends have met.
- **Gamma sits at a fixed fraction of the span** - `black + (white - black) * 0.5^gamma`, the place
  whose normalised value maps to one half - so it slides with the two ends, a gamma of 1 is exactly
  halfway whatever they are, and dragging it reads a gamma back out through the inverse of the same
  mapping. The three marks are triangles filled in the tones they stand for - black, a mid grey
  and white - which is what tells them apart on every preset (a hollow gamma
  is a triangle of the ground's color and reads as the black one on a dark preset); the
  outline is `text`, and `accent` while a handle is under the pointer, held or focused.
- **A drag reports `changed` every frame and `committed` at the release when it moved a number** -
  a press and a release on a handle that went nowhere focused it and edited nothing, which is
  Auto's rule for a drag - and the travel is absolute from the press, so the same travel driven
  twice moves the same distance. Escape during a
  drag puts the five numbers back and reports `cancelled` - a copy, since a `levels_t` is small
  enough to hold by value.
- **A field reports as a field does**: `changed` on every keystroke or scrub step and `committed` at
  Enter, at leaving after an edit and at the end of a scrub - never once a keystroke, which would be
  an undo entry per digit. `activated` and `deactivated` are the keyboard arriving at any part of
  the control and leaving it; a handle takes the keyboard when it is pressed, so Escape has an item
  to arrive at, but is no tab stop - the fields are the keyboard's route in.
- **Auto** reports `auto_pressed`, and `changed` with `committed` only when it moved a number:
  pressed over levels it has already set, it made no edit and an undo step for nothing is a step a
  person has to press Undo through.
- **A channel change reports `channel_changed` and nothing else** - the value did not move, only
  which of its four the control shows. The channel is the control's own state, written by its
  dropdown; `levels_set_channel` is the door an app's own channel tabs or shortcut use, a request
  the control takes on the frame after, as `curve_editor_select` is for the curve editor. With
  `no_channel` there is no dropdown and that door is the only way off the master.
- **A drag lives while the handle holding it is held.** The core can let go of a gesture with no
  release - the window loses focus, the input queue overflows - and a frame where the holding
  handle is neither held nor released ends the drag where it stands, with `committed` said once if
  it moved a number.
  A channel change during a drag (the door above) ends it the same way, on the channel it began
  on, before the switch.
- **Two handles pushed together can be pulled apart.** The last declared is topmost, so a press on
  a pair lands on the later one - which, with white at 1 and black a gap below it, is the one that
  cannot move. A press on overlapping handles goes to one that can, and of those to the one
  **nearest the pointer** - a steep gamma sits a few points from black, and a rule that always
  preferred the end made it a handle nobody could pick up. Only a tie, within a gap's worth of
  track, goes to an end before gamma: the range slider's rule.
- `read_only` shows every number and edits none, and its handles show the arrow rather than the
  axis they would move on; `disabled` takes no press and dims everything the control draws itself,
  the histogram included. Neither reports an edit.

**Photoshop's Curves** is the curve editor with a **backdrop** and no code of its own:
`curve_editor_options_t::backdrop` draws a histogram behind the grid at
`HISTOGRAM_BACKDROP_OPACITY`, `backdrop_channel` picks its channels and `backdrop_logarithmic` its
axis - through `_histogram_ribbon`, the one function the view draws with, so the two cannot drift.

### Gradients

A **run of stops** - positions in 0..1, each with a color and a midpoint - in one of three color
spaces, spread past its ends in one of three ways. It is a value in core, because nothing about it
needs a context: `gradient_evaluate(run, t)` is the whole of what a color at a place along it is,
and the software rasteriser, the shader and a tool baking a lookup table all answer with it.

```cpp
gradient_t sunset = {.space = color_space_t::oklab};
gradient_add_stop(&sunset, {0.0f, {1.0f, 0.53f, 0.0f, 1.0f}});
gradient_add_stop(&sunset, {0.6f, {1.0f, 0.0f, 0.4f, 1.0f}, 0.3f}); // the hint: halfway lands 30 % along
gradient_add_stop(&sunset, {1.0f, {0.13f, 0.0f, 0.27f, 1.0f}});
ui::style_t card = {.fill = ui::gradient(&sunset, {gradient_kind_t::radial, {0.5f, 0.5f}, {1.0f, 0.5f}})};
```

- **The blend is premultiplied, in every space.** `color_t{}` is transparent *black*, so a straight
  line from a color to it passes through a darker, half-transparent version of the color - a grey
  band on a light page. Premultiplied, a color fading out keeps its color while its alpha falls, and
  a transparent stop's own color is never seen. The closed form is `rgb = lerp(c0, c1, w)` with
  `w = a1·u / lerp(a0, a1, u)`: at equal alphas `w` is `u`, so everything that was drawn with a
  two-color gradient before is drawn bit for bit the same; a blended alpha of 0 is transparent
  black, which is what `0 / 0` would otherwise have made of it.
- **The spaces**: `srgb` is what a two-color paint has always been; `linear` blends light, which is
  brighter through the middle of a red to blue; `oklab` is perceptual, even in lightness and hue.
  OKLab is computed in float64 on the CPU, where its round trip is within 1e-5.
- **At a stop the run is that stop's color exactly**, in every space. The **midpoint** is CSS's
  color hint - `pow(u, log 0.5 / log m)`, 0.5 (and `{}`) the plain blend, 1 a hard edge. Two stops
  at one position are a hard edge too.
- **The spread** is applied to `t` before the run is looked up: `pad` holds the end stops, `repeat`
  tiles, `reflect` tiles mirrored.
- **The geometry** is two points in unit coordinates of the painted box: the axis for `linear`, the
  centre and a point on the circle for `radial` (a circle in pixels, not an ellipse over the box),
  the centre and the zero direction for `angular`, which turns clockwise on screen.
  `gradient_position` is that mapping. **No points - both zero - is the kind's own placement**,
  `gradient_default_geometry(kind)`, CSS's defaults: linear top to bottom, radial centred with its
  last stop on the farthest corner (so the corners are exactly that stop), angular about the centre
  from straight up. `{.kind = gradient_kind_t::radial}` is therefore a circle that fills the box and
  not one centred on its top-left corner.
- `gradient_add_stop` keeps the run sorted and puts a stop after one at the same position;
  `gradient_insert_stop` adds a stop of the run's own color there, so the picture does not change;
  `gradient_reverse` mirrors the positions and the hints; `gradient_distribute` spaces them evenly.
  A run holds `GRADIENT_MAXIMUM_STOPS` and refuses the next.

**As a paint**, a run is read when the frame is **emitted**, not when the paint is made - so it has to
outlive the frame, and a run changed between frames draws its new stops. Each frame keeps a table of
runs beside its clips and transforms; a record carries the index of its run, and a run equal to the
last one the table took is that entry again, so a page of two-color gradients costs the records and
the merges it always did. Every kind of record takes one: a rect, a stroke, a path's mask, a glyph,
and `add_convex` and `add_ribbon`, which lay it over the shape's whole bounds.

**A border takes a gradient.** A solid border is the rect record's ring, as it has always been; a
gradient border is a ring of its own - one closed `add_ribbon` between the box's outer contour and
its inner one, the corners flattened by `shapes`' chord rule - with the run laid over the box's
rectangle, drawn over the fill. The two agree within one feather. An image border still reads as its
tint: a picture laid round a ring is a nine-slice's job, and a skin says it with a sliced fill.

**Named gradients** are how a file says one and a style names it. `register_gradient(context, name,
run)` copies the run into one of `MAXIMUM_GRADIENTS` slots the context holds, and a paint takes that
slot's pointer - stable for the context's life, so registering the name again changes every paint
that points at it, the rule `register_sheet` follows. `theme_gradient(context, name)` finds one.

```
gradient sunset
- space: oklab                # srgb | linear | oklab
- spread: pad                 # pad | repeat | reflect
- stops:
| 0, "#ff8800ff"
| 0.6, "#ff0066ff", 0.3       # position, color[, midpoint]
| 1, "#220044ff"

style "hud.bar.fill"
- fill: gradient, "sunset", linear, 0, 0, 1, 0     # a kind, then the two points
- border: gradient, "sunset", radial               # a kind alone: its default placement
- text: gradient, "#ff0000ff", "#0000ffff", angular, 0.5, 0.5, 0.5, 0
```

The stops are a **block** - the rows directly under an attribute with nothing after its `:`, which is
the format's rule, and `- stops: |` is refused as a `|` that is not a token. `theme_load` and
`styles_load` register every `gradient` record before any style reads one, so a style may name a
gradient further down the file; a theme file is read whole first and a bad stop anywhere leaves the
pool as it was. A paint is **saved as the name of the slot it points at** - which is the name, so
code setting a different paint leaves no stale name behind, and a run the pool never held is refused
by `styles_save` with the style's name, since a file cannot hold a pointer. `gradient_read` and
`gradient_write` are the record's two halves, for an app's own document.

**The editor** (`gradient_editor`) is a column over the app's `gradient_t`, written in place: the
**ramp**, the run laid left to right over the checkerboard by the same paint a style takes; the
**track** flush under it, a house-shaped mark per stop with the stop's color in its body, hanging
from the ramp's bottom edge with its roof's tip on the stop's place - a tip that points at empty
space says nothing about where on the run the stop is; beside the two, at the run's right end, the
**remove button** for the selected stop - Illustrator's place for it, beside the stops it removes -
the small control, centred on the ramp rather than on the ramp and the track, since the run is what
it acts on; the selected stop's **position and color** (with no stop selected the color field is
`mixed`: an em dash and a swatch that claims no color, where `#000000` would read as a black stop
nobody chose), in a row that wraps the color field onto a line of its own below about 218 points
rather than cut its hex short; and, unless `no_settings`, the **space and the spread**, plus - given
`geometry` - its kind, the two points it is laid by and a preview of the run laid that way. The
keyboard walks them in the order they are seen: the track, the remove button, the position, the
color. The remove button used to end the stop row, where it was the one thing that wrapped: an
editor a little narrower than position, color and an icon put a line under the row for one icon.

- **A stop is a thing, not an index.** The run is kept sorted, so a stop dragged past its neighbour
  changes index under the pointer; the selection, the mark being held and the stop the picker is
  open for all follow the stop. The editor keeps an identity per stop for that, carried through every
  insert, remove and re-sort it makes; a run changed behind it (an app's `gradient_reverse`, a second
  editor) gets fresh identities with the selection kept at its index.
- **A press on the track's empty space** adds a stop with the color the run already has there and
  drags it in the same gesture; a press on a stop selects and drags it. A stop pulled off the track by
  `GRADIENT_REMOVE_DISTANCE` goes when it is let go - its mark wears the error tint while it is out,
  and the tint and the removal are one answer - and never the last two. Whether it is out is written
  **while the drag runs**, because the frame that reports the release has no pointer and no travel.
- **A drag lives while its item is held**: a window that loses focus ends it with the stops where the
  drag left them and `committed` said once if they moved, and a stop that was out is kept, since
  nobody let go of it off the track.
- **`committed` is an edit**: a gesture says it once, and only when the run is not the one its press
  found. A press and a release that moved nothing selected a stop and edited nothing, and a stop
  added and pulled straight back off the track reports `stop_added` and `stop_removed` with no
  `committed` - the run is the one it found, and an undo step for nothing is one a person has to
  press Undo through.
- **The diamonds** beside the selected stop are its two segments' midpoints, dragged between their
  stops and held `GRADIENT_MIDPOINT_MINIMUM` from either. They hang in the track at roof height,
  between the houses. Where one and a house overlap - two stops closer than a house is wide - a
  press takes the **stop**, the primary target, and dragging it clear uncovers the diamond: the
  diamonds are declared before the marks, so the marks are topmost, and drawn under them for the
  same reason.
- **The keyboard**: Left and Right walk the stops; with Shift they nudge the selected one
  `GRADIENT_NUDGE` (a tenth of it with Control or Super as well); Delete and Backspace remove it;
  Escape puts a drag back - an empty run back to empty - saying `cancelled`, and `changed` when that
  moved something; otherwise it lets go of the selection - declared only while it has something to
  do, so an editor inside a dialog hands Escape on. A double click on a stop opens the
  color picker for it; a right click selects it and reports `context_menu`, for an app's own menu of
  `gradient_*` calls.
- **A new kind writes its own default points.** An axis, a centre with a radius and a centre with a
  direction are three different things, and numbers kept across the change are a placement nobody
  chose. The two point fields show the geometry resolved - zero points as the kind's default - and
  write back only when edited.
- **Disabled is a wash**, never the run made translucent: a run whose stops were faded shows the
  checkerboard through it and says it *has* transparency, which on a light preset is what a disabled
  opaque ramp looked like.
- `gradient_editor_selected(builder, label)` answers from the entry the store committed at the end
  of the last frame - the store's one-writer rule, as `curve_editor_selection`'s - so asked in the
  frame a click moved the selection, it gives the one before.

**The field** (`gradient_field`) is the color field's anatomy: the leading zone is a swatch of the
run - laid by the editor's geometry when it has one, left to right when it has not, so the field and
its layer show one picture - the value slot says the stop count and the space, and the zone opens
the editor in a layer that keeps through a press inside it and closes on Escape once the editor has
had its chance at the key. `activated` and `deactivated` are that layer opening and closing, once
each however it happened, as `curve_field`'s are.

### The canvas

The surface an image-shaped tool sits on (`canvas_view`): an image at any zoom with
the point under the pointer held still through a zoom, scrolled by the core's own bars and wheel, the
checkerboard under its alpha, a pixel grid once the pixels are big enough to see, rulers in image
pixels with guides dragged out of them, a color probe, a selection, and a door for the app to draw
its own tools over it - so a sprite editor, a texture viewer and a sheet's inset editor are each a
thin layer over one component. The value is the app's: `canvas_t` holds the zoom, the guides and the
selection, and `= {}` is a canvas that fits its image on its first frame.

```cpp
ui::canvas_options_t options = {};
options.width = image.width;          // required
options.height = image.height;
options.texture = picture_texture;    // the gpu backend's copy
options.surface = &picture_surface;   // the software backend's - and what the probe reads
options.checkerboard = options.pixel_grid = options.rulers = true;
options.interactions = ui::CANVAS_INTERACTIVE;
options.box = {.id = "canvas", .width = ui::grow(), .height = ui::grow()};
ui::canvas_event_t event = ui::canvas_view(frame, &canvas, options);
if (event.clicked)
{
    canvas.has_selection = false; // an image tool's rule; the view never clears a selection itself
}
```

**Zoom is device pixels per image pixel.** 1 is one image pixel on one device pixel, on a Retina
display and a plain one alike - what every image tool means by 100 % - and an image pixel is
`zoom / scale(builder)` points on screen. It is clamped to `CANVAS_MINIMUM_ZOOM` .. `CANVAS_MAXIMUM_ZOOM`
(1/64 to 64). A wheel notch under the zoom's gate multiplies it by 2^(1/3), three notches to a
doubling, and a trackpad's fraction of a notch by its own fraction; a pinch multiplies it by the
factor it reports; `canvas_step_zoom` walks one ladder -
1/64 1/32 1/16 1/12 1/8 1/6 1/4 1/3 1/2 2/3 1 2 3 4 6 8 12 16 32 64 - whose ends are the clamp's.
`canvas_fit` puts the whole image inside the rulers, centred, at the largest zoom the room rule below
says fits: the answer is worked out in float64 and narrowing it rounds up about half the time, and an
image one rounding larger than its area is one that scrolls - a margin past both edges and a bar over
a picture that is all in view. `canvas_actual_pixels` is a zoom of exactly 1 about the view's centre. A zoom written into `canvas_t::zoom` from outside is applied
about the view's centre, and 0 fits.

**The view is exact, and the drawing is on the device grid.** The image's origin is carried from
frame to frame in float64, moved by exactly the scroll the core applied and by nothing else, so the
pad round the image and the rulers change what an offset stands for without the image jumping. The
image is drawn at that view **snapped edge by edge onto whole device pixels** - the rule the solver
and a nearest paint both follow - and everything the canvas draws or reports in image space is that
one drawn rectangle's mapping: `canvas_to_screen` and `canvas_from_screen`, the pointer and the
probe, the grid, the guides and the selection. So a grid line lands on the column where the drawn
pixels change, and an overlay placed through `canvas_to_screen` lands on the pixel the person sees.
**A zoom about a point is the one thing that reads the exact view instead**: through the drawn one it
would be off by up to half a device pixel, which at 1/64 is 32 image pixels, carried and magnified
into every notch after it. The point under the pointer holds to 1e-3 image pixels in the view, and
its drawing within half a device pixel.

**The room round the image is per axis.** An image larger than the area inside the rulers scrolls a
`margin` past its edges through the container's own offset and bars. One that fits has no scroll
range at all - there is nothing out of view, so there is no bar, and a wheel over it carries on to
whatever the canvas sits in - and is placed by the canvas's own origin anywhere the whole of it stays
in view, which is what keeps a zoom about a point exact on a small image and not only on a large one.

**The construction is one `virtual_item`** - the item and the scroll container at once, the code
editor's view shape. The wheel walk asks each element's item and then its container, deepest first:
a zoom's wheel is the item's claim - gated by Control or Super under `CANVAS_ZOOM`, with a mouse's
notch let through bare under `CANVAS_WHEEL_ZOOM` - and any other wheel scrolls the container. Everything inside is declared in the
solve, from the offset the solve settled on, in this order: the checkerboard (one record), the image
(the box's fill is the image paint, nearest from zoom 1 up and linear below it), an overlay box over
the whole viewport holding the pixel grid, the guides, the selection and the app's `draw`, the rulers
with their corner, and a grab strip per guide. Their results are read at the top of the next call
through `interaction`, the gutter's pattern, so an event reports in the frame its input arrived.

- **The pan** is Space held with the left button, or the middle button, by absolute travel from the
  press (`key_held`, never the OS's live state). The bars and the unclaimed wheel scroll the
  container whatever `CANVAS_PAN` says.
- **`CANVAS_WHEEL_ZOOM` lets a mouse's notch through, and nothing else.** The zoom keeps its gate
  and a notch reaches it with no modifier (`item_options_t::wheel_notched`), so a trackpad's
  two-finger pan - which arrives as the wheel - a Magic Mouse and momentum go on panning the view on
  both axes exactly as without the flag. A pinch and Control / Super + wheel zoom with any device,
  under `CANVAS_ZOOM`, which is what `CANVAS_INTERACTIVE` gives a canvas that owns its window too:
  the wheel and two fingers scroll the view on both axes, as they do in an image tool.
- **What the view makes is whole pixels.** This is a raster canvas: at every zoom above 1 a
  fractional edge cuts a drawn pixel in two, and a marquee and a guide sit on pixel edges in every
  image tool. So the selection drag rounds each of its two points to the nearest pixel boundary -
  after the snap, so a snap to a guide the view made stays on it - and a guide dragged out of a ruler
  or moved by its strip lands whole, a moved one at the press position plus the travel, rounded; no
  travel is no move, so a press alone never rounds a guide. `canvas_snap` itself stays fractional,
  for an app's own tools, and what an app sets is drawn where it says.
- **The selection** is a plain drag under `CANVAS_SELECT`, begun at the core's drag threshold, so a
  press that never crosses it is the app's `clicked`. It is normalised whichever way it was dragged,
  kept inside the image, snapped to a guide or an image edge within `CANVAS_SNAP_DISTANCE` points
  under `snap_to_guides`, and drawn as a pair of hairlines - the accent outside its edges and the
  color drawn on the accent inside them - so one of the two reads over any picture.
- **Guides** (`CANVAS_GUIDES`) are dragged out of a ruler - added on the frame the drag crosses into
  the view, following the pointer - moved by their grab strips, and removed when dropped back onto
  their ruler, decided by where the pointer was while the drag ran, since the frame of a release has
  no pointer in it. A guide is drawn as the same pair, the accent on the boundary and the color on
  the accent before it: a single accent line does not even read against the ground on the dark
  presets. `canvas_snap` finds the nearest guide or image edge on each axis within a distance on
  screen, for an app's own tools.
- **Escape** is declared only while a selection or a guide is being dragged, and puts back what the
  press found: the selection as it was, "none" included, with `selection_changed` and no
  `selection_ended`; a guide on its way out of a ruler goes again (`guide_removed`), and a moved one
  goes back (`guide_moved`). A drag the core lets go of without a release - the window losing focus -
  ends there as a release would.
- **The probe** is a number the event carries and draws nothing: the pixel under the pointer's floor
  from `pixels`, else from `surface`, straight alpha, with `pixel_valid` false outside the image. An
  app that keeps only a texture gets no probe, and the field says so; the view never reads a texture
  back.
- **A ruler is not the image.** The strips and their corner are drawn over it, so the pixel under
  one is a pixel nobody can see: `pointer_inside` and the probe answer false there, and a press there
  begins nothing on the image - no `pressed`, no selection, no click, no pan and no context menu.
  With guides off a strip is a plain box and its press would otherwise reach the canvas as one at a
  hidden pixel; with guides on a left press on a ruler makes a guide, which is all a ruler offers.
  `pointer`, the rulers' own mark and the wheel carry on over the strips as anywhere.
- **The rulers** are `scale_ticks` over the image coordinates at the strip's two ends, marked only at
  whole pixels - a ruler never marks a fraction of one - with the major ticks labelled, the left
  ruler's reading up the strip, a label that would not fit whole left out, and a hairline following
  the pointer along each.
- **Every event says what happened and only that**: `guide_moved`, `selection_changed`,
  `zoom_changed` and `view_changed` fire only on the frame their thing changed.
- **What the options point at must outlive the frame, not the call**: the probe reads `pixels` or
  `surface` during the call, `surface` and `texture` are read again when the frame is rendered, `draw`
  and `user_data` inside the solve, after `canvas_view` has returned, and the canvas throughout - the
  data grid's rule. Hand in what the app keeps.
- **Nothing drawn afresh every frame goes through `add_path`**: the grid, the guides, the selection
  and the rulers' marks are rects, and the grid is bounded by what the view shows - a 4096-square
  image at 16 draws as many lines as fit on screen.

`canvas_page` in pyco-ui-tests pictures it at scales 1 and 2 and reads its fourth view back per
pixel on both backends; the gallery's **Canvas** entry has every switch live and `--zoom <percent>`.

### The waveform

A sound looked at (`waveform_view`): decoded samples the app owns - `audio::decode`
hands over exactly this shape - drawn at any zoom for the cost of the pixel columns and never of the
samples, with a ruler in seconds over them, a selection, a playhead the app moves and the canvas's
zoom and pan. The value is the app's: `waveform_t` holds the window, the playhead and the selection,
and `= {}` shows the whole sound.

```cpp
ui::waveform_options_t options = {};
options.samples = clip.samples;          // interleaved float32 - the app's, and it must outlive the frame
options.frame_count = clip.frame_count;
options.channels = clip.channels;
options.sample_rate = clip.sample_rate;  // required: what turns a frame into seconds
options.show_playhead = true;
options.interactions = ui::WAVEFORM_INTERACTIVE;
options.box = {.id = "waveform", .width = ui::grow(), .height = ui::fixed(200.0f)};
waveform.playhead = audio::elapsed(mixer, playing);
waveform.follow = audio::is_playing(mixer, playing);
ui::waveform_event_t event = ui::waveform_view(frame, &waveform, options);
if (event.clicked)
{
    audio::seek(mixer, playing, event.time); // the one door the view has onto playback
}
```

**The window is seconds, kept in float64 on the caller's struct**, and both 0 is the whole sound. A
pan is absolute travel from the press, a zoom holds the second under the pointer still, and the
core's own scroll is added to the window as the canvas adds it to its origin - so all three are exact
however long the sound is. It is clamped between `WAVEFORM_MINIMUM_FRAMES` across, the deepest zoom,
and the whole sound.

**The construction is the canvas's: one `virtual_item` that is the item and a horizontal scroll
container at once.** The sound at the current zoom is the container's content width, so the core's
wheel, Shift with the wheel and the bar scroll it - **a sideways two-finger swipe pans**, which is
what a trackpad's pan is - and the content is never taller than the view, so a vertical wheel walks
on to the page around it. The zoom is the item's: Control or Command with the wheel, and a pinch,
under `WAVEFORM_ZOOM`, a notch being 2^(1/3) as on the canvas. `WAVEFORM_WHEEL_ZOOM` adds a mouse's
notch with no modifier, and only a notch (`item_options_t::wheel_notched`): a trackpad's swipe still
pans sideways and walks on vertically, exactly as without the flag. The pan is Space
with the left button, or the middle button, under `WAVEFORM_PAN`; a double click shows the whole
sound under `WAVEFORM_RESET`.

**The drawing is per device column.** Each lane - one per channel, or one of their mean under `mixed`,
read in place with no copy of the mix anywhere - is drawn column by column from a **min/max pyramid**
(charts/internal.h, the line mark's own, grown a sum of squares per block): the extremes of the
samples under a column at `WAVEFORM_PEAK_OPACITY` and their RMS whole inside them, two rects a column,
bounded by the view however long the sound is. A column is a descent to the coarsest blocks inside it
and the few samples at its two ragged ends, read directly; the pyramid's blocks are
2^`WAVEFORM_PYRAMID_BASE` = 64 frames at the bottom, which is the memory against the column's cost -
an eighth of the sound beside it, against four times at the line mark's pairs. Once a column covers
**fewer than two samples** the envelope means nothing and the samples themselves are drawn: a line
through them, with a dot at each once they are `2 * WAVEFORM_DOT_SIZE` points apart. `decibels` draws
the amplitude in dB below full scale with `WAVEFORM_DECIBEL_FLOOR` on the baseline; `no_rms` draws the
extremes alone.

**The pyramid is built once per sound**, on the first frame it is shown, in the store under the view's
id with a release hook, and **keyed on everything it is derived from**: the samples' pointer, the
frame count, the channel count, `version` and `mixed` - a buffer swapped at the same version is a
different sound, and samples changed in place say so by bumping `version`. A pyramid holds where the
extremes are and not what they are, so a stale one read through new samples is wrong only where the
sound changed shape, which is exactly the kind of mistake nothing reports. Measured on `release`: ten
minutes of 48 kHz stereo builds in 221 ms and holds 28.8 MB beside its 230 MB, and a frame of 1 600
columns costs 1.4 ms over ten seconds or over ten minutes alike.

**A long sound's pyramids are built where the app chooses.** The view's own build runs on the main
thread, on the first frame a sound is shown: well under a millisecond for a clip, which is why it is
the default, and that fifth of a second for ten minutes - a second and more for an hour - which is a
stalled frame. `waveform_summarize` builds the same pyramids, through the same function, so a column
draws the same from either; it reads the samples and touches no context, so it runs on a jobs worker,
in the job that decodes the sound. Handed over as `waveform_options_t::summary`, it is what the lanes
are drawn from, and **the view builds and holds nothing of its own** - one it built before the summary
arrived is given back on the first frame the summary is used, so a long sound is never held twice. A
summary holds every pyramid the view can ask of a sound, each channel's and with more than one channel
the mix's, so turning `mixed` on builds nothing either.

**A summary is used only while it was built from exactly the samples the options name** - the
pointer, the frame count, the channel count and `version`, the view's own key - since a pyramid read
through other samples draws a wrong envelope that nothing reports. One that does not match, or holds
nothing (never summarised, or freed), is not drawn from: the view builds its own, which draws right and
is the stall the summary is for, and says so with `diagnostic_kind_t::waveform_summary_mismatch` - on
every frame it holds, logged once. So the view is shown once both halves are there:

```cpp
struct loaded_t // the worker's while the job runs, the main thread's once it is handed over
{
    audio::context_t mixer;
    jobs::context_t jobs;
    const char *path;
    audio::decoded_audio_t clip;
    ui::waveform_summary_t summary;
    bool summarised; // the summary was built: a refused one is never handed over
    bool ready;
};

static void _ready(void *user_data, uint32_t worker_index) // on the main thread, inside an iteration of application's loop
{
    PYCO_UNUSED(worker_index);
    ((loaded_t *)user_data)->ready = true;
}

static void _load(void *user_data, uint32_t worker_index) // on a worker
{
    PYCO_UNUSED(worker_index);
    loaded_t *loaded = (loaded_t *)user_data;
    if (audio::decode(loaded->mixer, {.path = loaded->path}, nullptr, &loaded->clip))
    {
        loaded->summarised = ui::waveform_summarize(loaded->clip.samples, loaded->clip.frame_count, loaded->clip.channels, 0, nullptr, &loaded->summary);
    }
    jobs::run_on_main(loaded->jobs, {_ready, loaded});
}

// once: jobs::run(jobs, {_load, &loaded});  and every frame:
if (loaded.ready)
{
    options.samples = loaded.clip.samples;
    options.frame_count = loaded.clip.frame_count;
    options.channels = loaded.clip.channels;
    options.sample_rate = loaded.clip.sample_rate;
    options.summary = loaded.summarised ? &loaded.summary : nullptr; // must outlive the frame, as the samples must
    ui::waveform_view(frame, &waveform, options);
}
// at the end: ui::waveform_summary_free(&loaded.summary); audio::free(&loaded.clip);
```

A refused summary - out of memory - is not handed over, which leaves the view building its own on the
main thread as it does for a clip, rather than recording a summary that holds nothing on every frame.

Take the door for a sound longer than a few seconds and leave a clip to the view: `examples/audio`'s
hum is a second long and is drawn without one, since a one-second clip put on a worker would teach the
wrong rule. Never summarise into a summary a view is drawing from on another thread - build a fresh one
there and hand it over, then free the old one on the main thread after the last frame that draws from
it. Measured on `release` over ten minutes of 48 kHz stereo, the medians of three runs: the first frame
takes 206 ms building its own pyramids and 2.1 ms handed a summary, which a worker built in 317 ms - the
mix's pyramid too, a third pyramid of 14.4 MB beside the lanes' 28.8 MB.

**The ruler counts like a clock.** Past a second its rungs are 1, 2, 5, 10, 15 and 30 seconds, the
same in minutes, then 1, 2, 3, 6 and 12 hours - every audio editor's - because the value ladder's 2.5
labels its ticks 0:03 and 0:08 and its 100 seconds puts the marks at 1:40, 3:20 and 5:00; below a
second they are 1, 2 and 5 of a power of ten. A label is `m:ss`, `h:mm:ss` on a strip that reaches
an hour, and `.mmm` after either below a second, more digits once a rung is under a millisecond. It
is the canvas's ruler drawing, token for token: one ruler.

- **What the view makes is whole frames.** A selection dragged out lands on frame boundaries, since an
  edit applied to it acts on whole frames; what an app sets is drawn where it says. It is a plain drag
  under `WAVEFORM_SELECT`, begun at the core's threshold - a press that never crosses it is `clicked`,
  with the second it was pressed at - and normalised whichever way it went; Shift on a press extends
  the nearer end, Escape mid-drag puts back what the press found, "none" included, and a drag the core
  lets go of without a release ends there as a release would. The view never clears a selection on a
  click: what a click means is the app's.
- **`follow` pages by whole pages**, once the playhead has left the window and not while a gesture of
  the person's is moving it - never by the playhead's own delta, or the sound slides under a still
  playhead and nothing can be read. `waveform_reveal` is the least scroll that brings an instant into
  view, and `waveform_zoom_to_selection` makes the selection the window.
- **A waveform is a plot of a signal**, so it is drawn in the chart's tokens and not a control's: the
  plot's ground, the palette's first series for the envelope - measured on every preset against that
  ground, where a control's `accent` is a button fill and on Tiniri Dark all but vanished - the brush
  for the selection, with its edges in the envelope's color, and the axis for a lane's zero.
- **`samples`, the waveform and a summary must outlive the frame, not the call**: everything is
  declared inside the solve, after `waveform_view` has returned - the canvas's rule, and the data grid's.

`waveform_page` in pyco-ui-tests pictures it at scales 1 and 2 - whole, a tenth of a second under a
staged pointer, the samples themselves, mixed in decibels with a selection and a playhead, and
disabled - the gallery's **Waveform** entry has every gesture live and a Play toggle, and
`examples/audio` draws the hum it plays with the playhead at `audio::elapsed`: a click seeks the
playing hum, and on a stopped one sets where the next start begins.

### The diagram view

A `diagram::graph_t` (`docs/diagram.md`) drawn and edited: a canvas that pans and
zooms by the core's own rules, a ground that snaps, the nodes the app declares - each holding whatever
the app puts in it, inside a frame and a header the view draws - the selection and a marquee, moving,
collapse, frames round nodes, the keyboard, the clipboard and an overview in a corner - and
ports, wires and joints (below). The graph is the app's and the view edits it and reports: every edit is applied
and told as the events that undo it, **one group a gesture under one `committed`** - the app's undo step;
two edits that end in one frame's events - a move let go and an arrow pressed - are one step, in the order
they were made.
What a node *means* stays the app's, keyed by its id.

```cpp
ui::diagram_options_t options = {};
options.interactions = ui::DIAGRAM_INTERACTIVE;
options.snap = true;
options.overview = true;
options.clipboard_format = "application/x-my-graph"; // copy, cut and paste: the app's own format, or none of them
options.meaning = my_meaning;                        // the app's bytes for what the nodes copied mean
options.box = {.id = "graph", .width = ui::grow(), .height = ui::grow()};
ui::diagram_event_t event = ui::begin_diagram(frame, &view, &graph, options);
uint32_t count = 0;
const uint64_t *seen = ui::diagram_seen(view, &count); // only what this frame's view holds: the loop is theirs, not the diagram's
for (uint32_t index = 0; index < count; index++)
{
    diagram::node_t node = {seen[index]};
    ui::diagram_detail_t detail = ui::begin_diagram_node(frame, &view, node, {.title = title_of(node)});
    if (detail == ui::diagram_detail_t::whole)
    {
        ui::number_field(frame, "Amount", &amount_of(node)); // a field at every zoom, never a picture of one
    }
    if (detail != ui::diagram_detail_t::none)
    {
        ui::end_diagram_node(frame, &view);
    }
}
ui::end_diagram(frame, &view);
if (event.committed)
{
    record_undo_step(event.edits, event.edit_count); // in the frame's memory through the next frame: copy what you keep
}
```

- **A zoom is a scale.** The nodes stand in one subtree at the view's zoom (`box_t::zoom`), so a field in
  a node is shaped and hit at the zoom it is seen at, and a diagram unit is a point of that subtree.
  `diagram_view_t { x, y, zoom }` is the caller's - the view's top-left in diagram units and its zoom,
  written every frame, and set from outside what the next frame shows; a zoom of 0 fits the diagram,
  which a fresh view does once it knows its room - the frame after its first, which declares nothing.
- **The canvas is a core scroll container**: a swipe pans both ways at once (`free_pan`) and glides, the
  bars scroll, a marquee or a node carried to the edge scrolls (`edge_scroll`). Its content's origin is
  the view's own, kept in float64 and moved in whole device pixels - so a node is declared at a float32
  near where it is seen however far out the diagram runs, and stands on the same pixel either side of
  a move within the reach - past it, within a pixel in the frame of a step. Within 2^20 device pixels of the view the bars picture the whole diagram; past that, the room
  about the view. The view eases its own moves - `diagram_fit`, `diagram_reveal`, `diagram_zoom_to`,
  `diagram_step_zoom` - in diagram units, the zoom geometrically; it asks no eased scroll of the core.
- **The person**, each on a rule of the core's: the middle button pans anywhere, over a node and a control
  in one too (`item_options_t::enclosed_buttons`); Space with the left pans only while the canvas itself
  has the keyboard, and never under a carried drag; a pinch, Control or Command with the wheel, and under
  `DIAGRAM_WHEEL_ZOOM` a mouse's notch zoom about the pointer, a swipe never. A click selects, Shift adds,
  Command toggles, a click on one of several narrows to it at the release; a drag from the ground is a
  marquee - what it touches, or `marquee_wholly`, a frame only held whole - Shift adding, Command
  toggling, Escape putting back what it found. A node dragged moves the selection by one delta, the
  grabbed node's corner snapped where `snap` is on; the arrows nudge it, a grid step or one unit, Shift
  ten times that. Every such move ends in the frames' membership: a node let go wholly inside a frame
  joins the innermost one that holds it, and let go outside every frame leaves its frame - lit while the
  move is held, by the one function the release asks. A frame moves by its header with everything it
  holds, its body is ground, and its edges and corners resize it, its members staying where they stand.
- **Guides** (`guides`): while a node or the selection, a joint or a bend, a run's segment or a
  frame's edge is dragged, and the pen's next point, what moves lines up with what the person sees -
  `diagram::snap_guides` over the nodes the frame before showed that the move does not carry
  (`diagram::carried`: what it names, a frame's members and the bends that follow), their ports and the joints in
  view, within `DIAGRAM_GUIDE_DISTANCE` points on the screen at every zoom. A node or the selection moves its bounds
  and the grabbed node's ports; a joint or a bend its point; a segment its line, on its across axis alone; a frame's
  edge that edge alone, against the nodes. On an axis where a guide snaps it wins over the grid, the record put on
  the coordinate the guide gives; the other axis keeps the grid. **It lands exactly**: the grabbed
  record, a pen's point or an edge that is the line that won stands on the candidate's coordinate to the bit
  (`guides_t::from` / `at`), and the drag is put down by `diagram::move_to` with the grabbed record its anchor, so what
  shares its line - the bends across its pieces - keeps sharing it, which a step summed from a delta does not near an
  axis's zero. Command (Control off macOS) held while dragging -
  after the press, whose Command still toggles - sets the grid and the guides aside. The lines it lined up with, and a
  mark at each equal gap, are drawn in `diagram.guide` while the gesture is held or a drawing is under way, a point wide
  (`DIAGRAM_GUIDE_WIDTH`) on the screen at every zoom, on whole device pixels. The arrows
  nudge by the grid as ever.
- **The group is net**: a record's first `before` and its last `after`, so a drag of five hundred nodes
  over a thousand frames is five hundred events; `changed` says each frame the graph moved. Escape undoes
  the group as one and says `cancelled`, as a segment's drag let go where it began does;
  where that undo is refused - the app changed under the gesture
  what it touched - the graph stands and the gesture says `committed` with the group, which is what
  happened.
- **The chords** are declared only while the canvas itself has the keyboard - a control in a node keeps
  what it does not use from reaching the canvas: the arrows, Delete and Backspace, Command A, Escape,
  Command D (duplicate), F (fit the selection, else everything), F2 (rename) and, where a format is
  named, Command C, X and V. A paste lands its corner under the pointer and hands the app its bytes and
  the map from old ids to new (`pasted`, `meaning`, `map`). `diagram_frame_selection` makes a frame round
  the selection; `diagram_align` and `diagram_distribute` align or distribute it - the value's
  `align` and `distribute` - at the next `begin_diagram` at rest, one group under `committed` with the bends they
  leave in line tidied and the separation they cause, what they move eased as the separation's moves are; the view
  adds no chord, which menu offers them being the app's; `diagram_rename` renames a node's title in place, told as `renamed` with the text the
  app keeps.
- **Only what is seen is declared**: `diagram_seen` is the nodes this frame's view holds grown by
  `margin`, frames first, outer before inner, then nodes in id order; below `header_zoom` a node is its
  header alone (`diagram_detail_t::header`). A node with the keyboard inside it, the one a gesture holds
  and the one being renamed are declared whole however far off they are; at its header's detail a node
  keeps its footprint's width, its title cut, so what stands on its edges stands at every zoom. A node's
  size is written back from the rectangle the solve gave it, only from a frame that declared it whole and
  only where it differs from the record by more than the error of both measures - a device pixel at this
  frame's scale and one at the scale the view last wrote it at, half a pixel an edge each; a node the
  view wrote nothing of is held to this frame's pixel alone - so a pinch moves no version; a collapsed
  node's footprint is its header, a frame's size is the person's.
- **The overview** pictures the diagram and the view; a press or a drag on it centres the view on the
  point under the pointer, and what it pictures stands for the length of the hold, so a pointer held
  still holds the view still.
- **What a frame costs is bounded by the view**: a level of the ground's grid is drawn only while its
  lines stand `DIAGRAM_LINE_SPACING` device pixels apart (its dots `DIAGRAM_DOT_SPACING`), the coarser
  levels taking over below; the overview gathers the nodes into cells of `DIAGRAM_OVERVIEW_CELL` device
  pixels, one record a run, built again only where the graph's version or its own mapping moved.
  Measured (`pyco-base-tests`, debug): ten thousand nodes at a zoom of 0.06 are ten
  thousand headers in 65 ms a frame, the overview 488 records of 2400 cells.
- **The looks** are named styles over flat defaults from the theme's tokens, a skin saying only what it
  changes: `diagram.node`, `diagram.header`, `diagram.frame`, `diagram.ground` (its border paint is the
  grid's color), `diagram.selection`, `diagram.overview`, and `diagram.separation` - the hairline of the
  separation's preview (below).
- **A menu is about what it was opened on, a wire too**: a right press on a wire selects it first
  where it is not, as one on a node does, and `context_menu` names it in `diagram_event_t::wire` - the app opens a
  wire's menu (a branch's label, its shape) with no hit of its own.
- **Read-only** keeps the selection, the pan, the zoom, `activated`, `context_menu` and `double_clicked`;
  it drops every move, edit, rename and edit chord.
- **The view's numbers**, each the default a field of `diagram_options_t` left at `{}` takes where it has one:
  the ground is `diagram_ground_t { lines, dots, none }` (`ground`), its lines `DIAGRAM_GRID` (20) diagram
  units apart (`grid`, also what a move snaps to) with a major line every `DIAGRAM_GRID_MAJOR` (5, `major`);
  below `DIAGRAM_HEADER_ZOOM` (0.4, `header_zoom`) a node is its header alone; nodes are declared
  `DIAGRAM_MARGIN` (96, `margin`) points past the view; the zoom stays within `DIAGRAM_MINIMUM_ZOOM` (0.05,
  `minimum_zoom`) and `DIAGRAM_MAXIMUM_ZOOM` (4, `maximum_zoom`), a wheel's notch zooming by
  2^(1 / `DIAGRAM_ZOOM_NOTCHES`) (3). The overview, `DIAGRAM_OVERVIEW_WIDTH` by `DIAGRAM_OVERVIEW_HEIGHT`
  (180 by 120) points, stands in the corner `overview_corner` says, `diagram_corner_t { bottom_right,
  bottom_left, top_right, top_left }`. A fit leaves `DIAGRAM_FIT_PADDING` (32) points to the view's edge;
  an arrow with Shift nudges `DIAGRAM_NUDGE_FACTOR` (10) steps; a frame is resized to no less than
  `DIAGRAM_MINIMUM_FRAME` (40) diagram units and its edge grabbed `DIAGRAM_RESIZE_GRAB` (4) points past its
  band; a duplicate stands `DIAGRAM_DUPLICATE_OFFSET` (2) grid steps off what it was made of.

#### Ports, wires and joints

- **A port is an item the view declares after its node**, over it, its border uncut, placed by an anchor
  (`box_t::anchor`) from this frame's rectangles through the value's own mapping (`diagram::place` with the
  footprint and the offset handed over): a `row` port level with the row the app named for it by
  `diagram_port` after that row's control - its middle held into the row's clip, so a closing body carries it
  up to the header - a `spaced` one spread along its side as drawn, an `at` one at the app's offset; `inside`
  stands it inside the border by its own size. A `row` or `spaced` port's offset is written back as a node's
  size is, past both measures' error. A node drawn as its header gathers its connected ports to one mark a
  side, and draws none of its unconnected ones (`hide_unconnected` asks the same of an expanded node).
- **A wire's route is one function** for the drawing, the hit, the marquee, the preview, a marker and the
  doors: a curve (its handles `DIAGRAM_CURVE_SHARE` of the distance along each end's normal, never under
  `DIAGRAM_CURVE_FLOOR`) flattened to a quarter of a device pixel, a straight line, or an orthogonal L, Z or U
  that leaves each port by `DIAGRAM_ORTHOGONAL_LEAD` along its normal. Each route a frame draws is kept for the
  frame after's hit and the doors. A kind's paint, width and dash (`diagram_kind_t`) draw its ports and its
  wires; `wire_run` draws a wire as a run from its `from` end's paint to its `to` end's, `arrow` an arrow at a
  `to` end that is a port (a joint takes none).
- **A wire's own look, and flow** (`wire_look`): the app's word on each wire drawn - a net's
  voltage, a path that ran, a wire marked - asked as the view draws, in the content's drawing at `end` on the main
  thread, once a frame per wire drawn and never for one culled, so what it costs is bounded by the view. **A run is
  asked by its id**, its first wire's, and every piece takes that look: the person sees one wire. It declares
  nothing. False, or a field left 0, falls back field by field to the wire's `from` kind, then to `diagram.wire`'s
  look; a paint given replaces a `wire_run`. A selected wire is drawn in `diagram.selection`'s paint, its flow over
  it in its own; the hop over a crossing and the dot where a net parts take the wire's look as it resolves.
  **A flow** (`diagram_flow_t`) is a pattern over the wire's stroke - dashes half a period long, beads of
  `DIAGRAM_FLOW_DOT` times the width, chevrons of `DIAGRAM_FLOW_CHEVRON` times it pointing the way - laid in one pass
  along the polyline the stroke drew, curved, routed or straight. Its phase is `time(builder) * speed /
  motion_scale` modulo the period, from the wire's `from` end and a run's from the run's, so a run lines up at its
  bends. **At a motion scale of 0 it stands still** at its phase at time 0, its way shown, and asks nothing - which
  is how the golden pages draw it. Moving, the view asks a frame for when its fastest pattern drawn next moves a
  quarter of a device pixel (`request_frame_at`) - a consequence of this frame's drawing, never a standing ask:
  nothing flowing in view asks nothing. A period under `DIAGRAM_FLOW_FLOOR` device pixels draws no pattern and asks
  no frame. **No mark is laid on a crossing the router knows** - a hop's arc wide,
  for the wire across and the wire down, hops drawn or not: a still bead there reads as a junction that is none. `diagram_wire_drawn` answers the look a wire was drawn in.
  The examples show it: the schematic colors its supply nets by net name and traces the probed net in dots
  flowing away from the probe ("Trace net"), and the flowchart traces the fewest wires from a start to a shape in
  arrows ("Trace from Start"), each answering from maps of its own walked again only where the graph's version moved.
- **Connecting is a drag** of the view's own flavour (`own_format("diagram")`, which no wildcard target
  takes), a link: from a port a fresh connection, from a connected port of capacity one its wire picked up by
  that end. **One function says whether a release over a port takes it** - the value's `can_connect` or
  `can_reconnect`, a full port of one giving its wire up, then the app's `accepts` - and lights that port in its
  own look (`no_drop_highlight`: the preview running to it is the picture); the drop asks it again and connects,
  replaces or reconnects, one group under one `committed`. A click picks a connection up, carried, and the next
  left press puts it down. **Over its own port a connection is put back** (`drag_source_t::put_back`), held or
  carried - from its first frame, a drag begun in the events another ended in among them - and nothing is told;
  let go over anything else that takes nothing - or, carried, put down there,
  which the core refuses and the view turns into a cancel - it is `wire_dropped`, told with its port and the
  point, and a wire picked up is removed. Alt and a click take a port's wires. Which it was is the core's word
  of the event that ended the drag (`item_t::drag_put_back`), never where the pointer stands at the end of the
  frame's events - a release on its own port and a move after it in one frame's events was read as a drop on
  nothing, and a picked-up wire removed. **The port the input acts on is declared in the frame it acts in** -
  a drop told on it, its connection picked up - its node declared wherever it is and the port drawn however its
  node is: a port lit under a held connection whose node the app collapses in the frame of the release takes
  the drop, and the core says of no drop that it found nobody (the lists' rule).
- **A joint is an item at its record's point**, under the nodes as the wires it stands on are, a junction of
  three wires or more half again as large; selected, moved, nudged and deleted as a node is. A double click on
  a wire splits it; a drag across any segment of a wire moves that segment alone, its ends moving or standing by
  one rule (**Editing a run** below) - a routed wire's segment taking joints where its drawn route
  needs them, as waypoints, the wire routed still.
- **What the pointer is over is one function** (`diagram_hit_at`), which `hovered` and `pressed` are told: of
  what the last frame drew, topmost first as declared - the nodes the later first, each under its ports, a port
  and a joint by their marks, a node by its footprint, a frame by its header and its edges, its body ground;
  then the joints; then on the ground a wire within `DIAGRAM_WIRE_GRAB` window points. It is of the diagram
  alone: where an item of the app's - a marker - is under the pointer, `hovered` is none and the door says what
  lies beneath. A press acts by its item and is told by the function, and the two part only within half a device
  pixel of a mark's edge, where the solve's snapped rectangle and the exact mark disagree.
- **A marker is the app's item** (`begin_diagram_marker`) at a point of the diagram or at a distance along a
  wire's route as this frame draws it - so it rides its wire in the frame a node is dragged - its own size, the
  layout aligning it (`align_x`, `align_y`); `upright` draws it at the interface's size whatever the zoom.
  `diagram_wire_point` answers where a distance along a wire stood, last frame.
- **Under the app's tool** (`tool = app`) the left's press on anything of the view's own is told as `pressed` and acted on by
  nothing - no selection, marquee, joint, connection or move - while the app's controls in a node, the pan, the
  zoom, the chords and `hovered` are as ever.
- **The looks**: `diagram.port` (`hovered` is a port lit under a connection it would take) and
  `diagram.joint`, a wire in its kind's paint and `diagram.selection` when selected. Measured (`pyco-base-tests`,
  debug): ten thousand wires in view are about 130 ms a frame.
- **Wires routed round the nodes** (`diagram_options_t::overlaps.wires`): the view keeps a
  `diagram::router_t` of its own (`docs/diagram.md`, "The router") and routes its graph's `orthogonal` wires
  through the graph's door with its `flow` and its `grid` - `diagram::route(&router, graph, {.flow = flow,
  .grid = grid})` routes an app with no view the same, to the bit. It routes at the first reader of a route in a
  frame - a marker's anchor on a wire, or the drawing after the frame's sizes are written back - and only where
  the graph, its version or those options moved: a frame at rest routes nothing; a held move, applied before
  anything is placed, routes every frame, again only what it changed, so a marker rides its wire through a drag.
  In a frame whose own write-backs move a record a route stands on - a node grown, a port's offset written - a
  marker placed before them stands on the route from before them, and on its wire the frame after. **A wire is
  drawn on its route where both its ends stand as their records say** - a joint, a port of a node not declared,
  or declared whole and open - and the route ends at those records' places now; a node on its way open or shut,
  or drawn as its header, has its wires drawn as without the switch, from their drawn ends, and routed again
  once it holds. So a route's end stands within the write-back's error of its port's drawn centre - a device
  pixel at each of two scales, under the port's mark. The one door is everything downstream: the drawing, the
  hit, the marquee, a marker, `along` and `length`. Curves and straight wires are never routed; `overlaps.nodes`
  is the separation's (below).
- **The router's marks** - `hops`, a bump `DIAGRAM_HOP` points either side and above on the wire running across
  a crossing of two nets, held within `DIAGRAM_WIRE_GRAB` window points, and `dots`, a disc where one net's wires
  part - are drawn over the routes and never into them: the hit, `along` and `length` read the route. Off by
  `{}`.
- **A routing too large for a frame goes to a worker** where the app hands a pool (`diagram_options_t::jobs`):
  where a call would search `diagram::ROUTER_WORKER_CONNECTORS` connectors or more (`diagram::route_searches`)
  and no move is held, a worker routes a copy of the router and of its input, one job a view. The view draws
  the routes it had meanwhile - a wire whose ends moved since its route, as without the switch - and takes the
  result, handed back through `run_on_main`, only where it has routed nothing since the job began; then routes
  on to the version then current by the same decision. A held move routes on the main thread whatever it
  searches: on a worker a dragged node's wires would trail the hand. The landing's iteration is followed by a
  frame (the jobs hook), so a loop at rest under `on_demand` draws it. The job allocates from the ui context's
  allocator on the worker, and a view gone with one in flight leaves it to free itself as it lands - the pool is
  updated, or destroyed, before that allocator goes.
- **A routing refused its room**: on the main thread the frame is marked refused
  (`mark_refused`), the wires are drawn from what the router answers - as it was, or unrouted where it was emptied - and
  the next frame asks again. A job refused on the worker is thrown away where it lands and asked again; a job that cannot
  begin (its own room, its copy of the router, its input) is routed on the main thread, as when the queue is full. Each
  is said once until a routing lands.
- **A separation refused its room**: nothing moves and nothing is drawn of a plan - the frame marked
  refused, the next one asked for, and said once until a separation lands. What was asked is kept and asked again: the
  separations asked, an expand's marks. A separation made whose events cannot be kept to be told is undone whole first,
  so nothing is made the app is not told of. A preview's plan refused is not drawn - on a worker it is thrown away where
  it lands - and the hand-off's job holds every node the person holds or none. An ask whose room is refused is said
  and not kept (its ids are the frame's); an ease refused places the node without easing, and is said too.
- **What overlaps** (`diagram_overlaps(builder, view, &out)`): `diagram::route_overlaps` over the routes the
  last frame drew - routed or not, curves and straight wires too - among the obstacles they were drawn among,
  kept with them; and every two of those nodes that lie over each other, `overlap_kind_t::nodes` at a
  margin of 0 - touching is none - whatever frame each stands in, what a person sees, after the wires' and in id
  order. One frame's picture, as `diagram_hit_at`'s answer is. What a view shows of it is the app's.

#### Wires the person owns

A **run** is a chain of `straight` wires through bends (`docs/diagram.md`, "The records"): drawn exactly where it
was put down, kept square by a move, and fixed for the router.

- **The pen** (`tool = wire`). A click on a port, a joint, a wire - a junction made there - or the ground - a
  loose end made there - begins a drawing. From its last point to the pointer an elbow of two segments is drawn
  in `diagram.selection`'s paint: the axis the pointer moved along first leads, `/` flips it, Shift draws a
  single free segment. Each click puts the elbow down - a bend at its corner and one at the click, or one where
  the two line up. A click on a port, a joint or a wire ends the drawing there, a double click where the pointer
  is, as a loose end. Backspace takes the last point back; Escape puts the drawing down undrawn (`cancelled`).
  **Nothing is made until it ends**, so the whole drawing is one group under one `committed`: the start's
  junction or loose end, the bends, the end's, then the straight wires in order, then **the run tidied**
  (`diagram::tidy`) - a bend going on in line or standing on a neighbour, among its points and a
  joint it starts or ends at that it made a bend, closed up, so clicks in line make one piece; a fold - the run
  turning back along its own line - closes too, the run ending where its end was put down.
  A drag let go and an arrow tidy the joints and nodes the move changed the same way, told after the gesture's group
  in its one step; a bend a double click split onto a wire stays until a gesture moves it, or passes it. What the run connects is asked
  as a connection asks - `can_connect`, then the app's `accepts` - a port that refuses never ending it, and the
  port it would end at lit as a connection lights it. Points snap where the view snaps; a port's is its record's
  place, which the run's first segment is square with. Under the pen the left's press selects and moves nothing,
  a double click is the pen's - never told as the ground's `double_clicked` - and Escape with no drawing under
  way is not the view's: the selection stands and the key goes on to the app, whose word it is to put the pen
  down.
- **Editing a run** (`tool = select`): a click on any of its wires selects the run whole (Shift and Command add
  and toggle the run). A bend is dragged as a joint is, and `diagram::move` keeps the run square - the bends
  next to it follow across their segments, a bend in line passing the pull on. **Every piece
  stays square**: where the line reaches an end it cannot carry - a pin whose node stays, a joint
  another wire holds - a jog is made there, at a pin behind its lead, where the piece was once left slanted; a pin is
  read where it is drawn, never anywhere on its node, and a point dragged into line is tidied away at let-go, the run
  square with the fewest bends. **A run never folds back on its own line**: a point dragged along
  its line past its neighbour - a loose end back past a split point, a split point past the end, a pin moved past a
  bend of its run - is drawn as it stands while held, and at let-go the bend it turned back at closes, the run ending
  where its end stands: a loose end dragged back ends the wire where the person let go. A pin and a junction stand;
  a jog's lead that turns back to its pin closes too. The same holds for a node moved, align, distribute and the separation. **A segment
  dragged across moves alone** (one rule for a run's piece and a routed wire's segment): each of
  its two ends moves as named where every other wire at it leaves it along the drag - read as drawn, a straight
  wire along its own line and a routed one along its route's first segment from that end - so each only stretches:
  a corner, a loose end. Any other end **stands, and a new joint moves with the segment, a jog between them growing
  with the drag**: at a port a lead's length out along its normal, the piece from the port standing, and the joint
  that moves on the segment's line at the lead's place along it (a pin facing along the drag
  leads out and back, and the segment moves square); a bend in line,
  pinned or not, since one stands in a run only where the person put it to divide the line; a junction. A point of a
  routed wire's drawn route takes a joint, a waypoint, and the wire stays routed, each piece between its joints the
  router's - so a routed wire split by a double click drags half by half, and a Z's middle segment
  is the rule's case of two corners. A slanted segment moves freely, every end of it but a port's as named. One
  group with the joints and wires made; **its drag let go where it began is no edit** - what its begin made is taken
  back whole, told as `cancelled` as Escape's is, with no tidy and no step of the history. Delete
  removes the selected wires and then the joints of their runs left holding nothing. **A selected corner deleted
  keeps its run square** (the value's `remove(joint)`, so cut and an app's removal keep it
  alike): the corner takes out its step - the corner beside it goes too, a parallel piece moves across onto the
  other's line and the two become one wire - and a bump is taken out whole. Where no square shape with fewer
  corners keeps the run's ends where they are - a single corner between two ends, a Z between two ports - it closes
  up straight.
- **The look**: a bend is drawn as nothing but its wires - its item there all the same, hit and dragged - but
  under the pointer or selected, when it is drawn as a joint is; a loose end, a joint holding one straight wire,
  is a small open square in `diagram.loose_end`; a junction stays a dot.
- **The router takes the runs** (`overlaps.wires`): the view hands them to `route_input` and the router, on the
  worker too, so the other nets are held off a run's lines, and a run's hops and dots are drawn over its pieces
  where every stop of it stands as its record says.
- **"Keep this route"**: `diagram_wire_route(builder, view, wire, &out)` answers a wire's route as the last frame
  drew it, from its `from` end; its corners between the ends are what `diagram::own` takes, so an orthogonal wire
  the router drew is owned as it was drawn. "Route automatically" is `diagram::release`.

#### Nodes moved apart

- **With `diagram_options_t::overlaps.nodes` the view separates its graph** through the graph's door
  (`docs/diagram.md`, "The separation"), its `grid` the margin and its frames' header the `header` - the header's
  height in diagram units, which no zoom moves - so `diagram::separate` with those options separates an app with
  no view the same, to the bit. **Where an overlap is made**, holding what the person placed, in that edit's group
  under `committed`: a move let go (its moved roots), an arrow (the nodes it moved), a frame's resize let go (the
  frame, its new members separated inside it), a paste and a duplicate (the new nodes where they landed), an
  expand at its chevron (against the node's open footprint, in the chevron's frame), and a field grown as the
  keyboard leaves its node (the node, and the node the keyboard went to, so the press that took it there sends
  nothing under the pointer away). Never on a collapse, a size written back or a keystroke; a field's commit that
  keeps the keyboard is the app's, through the door. **A node never seen open** - its open footprint never
  written - is separated where that footprint is first written, after the write-backs and before the routing, as
  its own step the next `begin_diagram` tells: only where it was expanded since, by the person or the app, so a
  node first written because a pan reached it is never separated. The switch going on moves nothing.
- **Never while a gesture of the view is held** - a move, a resize, a press, a marquee, a pan, a connecting drag,
  the overview held. What is asked meanwhile is made at the gesture's end, as one separation with the gesture's
  own, holding the union of what the person placed, in its group; where the gesture has no group, as its own step
  in that end's frame. Escape on a move puts the move back and makes no separation of its own - what was asked
  during it is still made at its end, holding its own nodes.
- **Membership first, by geometry, then the separation**: a gesture's end decides membership once -
  a move's moved roots, or a resize's frame and then the nodes it touches against the records as the frame's step
  left them - as a pure function over a copy of the graph's records, and the release applies that answer.
- **What it moves eases** from where it was drawn to its record, in diagram units over `DIAGRAM_VIEW_SECONDS`
  times the motion scale - at its record at once at a scale of 0, never `box_t::motion`, which would read every
  step of the content's origin and every zoom as a move. A clock that begins in a frame begins at nothing: the
  ease's first frame takes none of that frame's delta, so the frame of the release draws it where it stood; one
  moved again on its way starts from where it is drawn, and a record moved by anything else ends it at its
  record. A frame eases its whole rectangle, a joint its point; the held never ease. While anything eases the view
  asks for the next frame; at rest, nothing. **An easing node's wires** are drawn from their drawn ends - its
  ports stand where it is drawn and are not held at their records - and on the router's route once it arrives;
  the separation being made at declaration, before anything is placed, the router routes against the records in
  the very frame.
- **The preview**: while a move or a resize is held, every frame the version moved, the plan the release would
  apply - the gesture's membership played on a copy of the records, and the plan over that copy - drawn over the
  nodes past a box of no size: each node it would move outlined at its would-be place, each frame that would grow
  at its would-be rectangle, a hairline in `diagram.separation`. Nothing with the switch off; gone at the release
  and at Escape. **Past `DIAGRAM_SEPARATION_WORKER_NODES` (1 500) nodes it is planned on the worker** of
  `diagram_options_t::jobs`: the two arrays the plan over records reads copied on the main thread (some 0.08 ms
  at ten thousand nodes, on release as on debug), one job a view, the newest landing for the gesture under way drawn - a frame or two
  behind the hand, and nothing before one lands - and a landing from before the gesture, or from a move Escape put
  back, thrown away. A release always plans in its own frame.
- **The app's door** (`diagram_separate(builder, view, held, count)`): the whole diagram separated with `held`
  where they stand, by the next `begin_diagram` at rest, as its own group under `committed` - a template of nodes
  the app added, a field committed, a file opened. The ids are copied at the call into the frame's own memory,
  two calls before that begin are one separation holding both, and `{}` holds nothing, the pinned nodes fixed.
  Whatever `overlaps.nodes` says: the switch is when the view separates by itself.
- **A frame made round the selection** stands off it by `DIAGRAM_FRAME_PADDING` with the frame header's own
  height above that, so separating a frame just made moves nothing.

#### The looks and the symbols

**A look is a style file**: a theme's named styles and nothing else, loaded with `styles_load` - the golden pages'
three are `tests/ui/assets/diagram_substance.pdoc`, `diagram_blueprint.pdoc` and `diagram_schematic.pdoc`. What a diagram
says of itself stays the app's, in its options - its kinds, its nodes' accents, its ground's kind and grid (the grid
is the diagram's unit, which snapping and the router read) - and **the app's word wins over the look, and the look
over the flat**: a kind's paint, width and dash over `diagram.port`'s and `diagram.wire`'s, a node's accent over
`diagram.header`'s fill. A page with no look draws as it always did: every flat paint is a theme token, so every
preset in the theme picker changes the flat look (`diagram_light_page`). An app that wants its kinds' colors in a
file reads named styles of its own into its kinds table with `theme_style`.

| Name | What it draws | Its flat |
| --- | --- | --- |
| `diagram.ground` | the canvas's fill; its border is the grid's major lines | `background_recessed`, `border` |
| `diagram.ground.minor` | the grid's minor lines, its border | the major's at 0.45 |
| `diagram.node` | a node's frame, `hovered` too | `background`, `border`; hovered `text_muted` |
| `diagram.header` | a node's header; its `text` the title's | a faint wash of `text`; `text`, or `text_on_accent` on an accent |
| `diagram.frame` | a frame round nodes; its `text` the title's; `hovered` a frame lit under a move | the accent's wash; `text_muted`; hovered the accent |
| `diagram.selection` | what is selected, round it | `accent` |
| `diagram.port` | a port's mark; `hovered` lit under a connection | `text_muted` ringed in `background`; lit the accent |
| `diagram.pin` | a symbol's port; `hovered` lit | nothing; lit the accent's ring |
| `diagram.wire` | a wire a kind says nothing of | `text_muted`, `DIAGRAM_WIRE_WIDTH` |
| `diagram.joint` | a joint, and the router's dot, filled with its wire's paint | `text_muted` |
| `diagram.symbol` | a symbol's tint, its `text`; `hovered` an outline round it | `text`; hovered `text_muted` |
| `diagram.shape` | a shaped node: its `fill`, its outline's `border` and `border_width`, its words' `text`, each state | `background`, `border`; hovered `text_muted`; `text`, or `text_on_accent` on an accent |
| `diagram.label` | a part's label, its `text`, `face`, `font_size` | `text_muted` |
| `diagram.overview` | the overview's box | `background_raised`, `border` |
| `diagram.separation` | the separation's preview | the accent |
| `diagram.guide` | a guide's lines and its gap marks, while a drag is held or the pen draws: `fill`, and `border_width` their width | `guide`, unset `danger`; `DIAGRAM_GUIDE_WIDTH` |

- **A guide is the theme's `guide` by default, not its accent**: the accent is the
  selection's, the marquee's and a lit frame's, and a guide in it would not stand apart from a node selected. Nor is it
  `danger`, the color of destructive actions: a theme that softened its delete button's red would recolor every guide
  with it. **Quiet by choice, a point wide**: every preset's `guide` is a translucent hue chosen by eye on that
  preset's canvas, and a guide is `DIAGRAM_GUIDE_WIDTH` points wide on the screen at every zoom, laid on whole device
  pixels - two at a scale of 2 - so it stays crisp; a gap mark's bar and its two ends take the same width, the ends
  six points long. A guide one device pixel wide, as it was, needed a strong color to be seen at all. **No
  device pixel is laid twice**: a translucent paint laid twice darkens, and the core multiplies each primitive's alpha
  and composites no group, so the guides' rects are laid disjoint - what an earlier one covers cut out of a later one,
  so spans meeting on one line merge, a crossing is left out of the later line, and a gap mark's ends stand beside its
  bar. A theme that leaves `guide` unset draws its guides in `danger`, opaque; `diagram.guide` stays the app's style to
  set, its `border_width` over the width.
- **A port's mark is its kind's figure** where the kind names one (`diagram_kind_t::figures`, `icon`, `icon_wired`):
  drawn `DIAGRAM_PORT_SIZE` square in the kind's paint, `icon_wired` once a wire holds the port - Blueprint's hollow,
  then filled - and lit, ringed. A kind with none draws the look's box.
- **A symbol** (`diagram_node_options_t::figures`, `icon`): the node is that figure and nothing of the view's round it
  - no frame, header, chevron, padding or collapse - at its own box in diagram units (its viewBox: a pin the drawing
  puts on the grid stands on the diagram's), turned and mirrored with its record, its outline turned before it is
  rasterised (`icon_options_t`), so it is crisp at any turn and zoom and in tiles past one atlas entry. It is `whole` at
  every zoom, being its own detail; its footprint the box drawn, turned; its tint the node's `accent`, else
  `diagram.symbol`'s; selected, `diagram.selection` round it. Its ports are `at` on its pins and drawn in `diagram.pin`;
  a double click anywhere on it activates it, a symbol having no header. A text body stays upright: only a symbol
  turns.
- **A shaped node** is a node whose record has an outline (`diagram::outline_t`, the value's,
  `docs/diagram.md` "Outlines"): drawn as its outline - no frame, header, chevron or collapse - **round its words**.
  Its title is laid out where it is declared, with the scope's face and size at the view's zoom, on one line or
  wrapped at the room the app's `width` leaves (`width` is the footprint's on every node), and the footprint is the
  outline's own function of that rectangle (`diagram::outline_footprint`), declared fixed - so a diamond twice its
  words and a pill whose ends are half its height are right in the frame the words change, and none is sized by the
  solver. The measure is kept by node and laid out again only where what it read moved: the words, the width, the
  outline, whether it stands sideways, the face, the size or the zoom. **Its record takes the footprint it worked
  out**, in units, never the rectangle the solver drew it in read back - so a width the app holds is the record's to
  the bit at every zoom - written where it moved past the size error, as every node's. **It is
  drawn as quads**: its fill a fan, a document's a ribbon between its top edge
  and its foot, its outline a stroke inset by half its width so it stands inside the footprint, a subroutine's bars
  and a cylinder's front edge strokes of their own - never a path in the atlas, so it is crisp at every zoom and a
  rename makes nothing to cache. The node's `accent` fills it, over `diagram.shape` over the flat, its words then
  `text_on_accent`; hovered, the flat outline is stronger; selected, `diagram.selection` strokes the outline in place
  of its border. **Its hit is its outline**, the core's and the view's alike (`hit_polygon`, and `diagram_hit_at` by
  `diagram::outline_holds`): a press in a diamond's empty corner is the canvas's. Its ports stand on the outline,
  where `place()` puts them, drawn as a symbol's pins - nothing at rest, lit under a connection that would take them -
  and its labels off the outline. A rename is the list's one-line field in place of its words, with an em of room
  past its text so a typed character lands in its frame; held to a width, the field scrolls, else the shape grows
  round it, and the wrapped words come back at the commit. Its body is its words and its labels: `whole` declares
  labels only. Below `header_zoom` it keeps its record's footprint, its words laid in as they fit and cut, and
  nothing is measured or written back. Turned and mirrored with its record, its words upright. An outlined node
  declared with `figures` too is drawn as its outline - the record is what `place()` reads - and the frame says so
  (`outline_with_figures`).
- **A part's labels** (`diagram_label`, inside the node as `diagram_port` is): words beside the node at the point
  `diagram::place` puts an `at` port on the label's side and offset - one mapping with the pins, so the two agree at
  every turn and mirror - `gap` units out from that side as drawn, the words standing off it (a left side's end at
  the point, a right side's start, a top's bottom, a bottom's top, centred along it) and **upright at every turn**.
  It zooms with the diagram, is no footprint - no obstacle, no separation, not in the overview - and is hit as its
  node: a press on "R1" selects and moves R1, a menu on it is R1's, a double click activates it. Below `header_zoom`
  it is not drawn.
- **The router's marks**: a hop is its wire's own; a dot is drawn as a joint is, `diagram.joint`'s look filled with its
  wire's paint - the kind's where it says one.

#### The consumers

**`examples/node_graph`** is the view in a material graph, in Substance Designer's manner. Its nodes are Noise,
Gradient and Shape; Levels, Curve and Gradient Map; Blend (five modes, a mask, an opacity); and Output. Each shows
the 256 x 256 picture it makes. Each holds the authoring family's own controls - `levels` over its input's
histogram, a `curve_editor`, a `gradient_field`, number fields and dropdowns - solved at the view's zoom and
dragged there, a handle staying under the pointer that drags it. A right pane shows the active node's picture large.

- **What connects to what is the app's `accepts`**: `grayscale` into either kind, `color` into `color`, and never a
  cycle (a walk downstream through `net`).
- **A picture is worked out in the frame something changed, never per frame.** The nodes run in topological order,
  each keyed on its kind, its parameters' serial and each input's node and serial. A node whose key moved has its
  rows run on `parallel_for` and its texture updated whole, so a change works downstream and touches nothing else.
- **One history holds the view's groups** (`diagram::undo` and `redo` over the copied edits) **and the app's own
  parameter edits**, the latter pushed at a control's `committed`. Command or Control and Z reach it from anywhere,
  through an item round the window that names the chords.
- **"Add here" comes from three places**: the ground's menu, a double click on the ground, and a connection let go
  on the ground, the new node then coming connected. **`wire_dropped` is told for a connection let go over anything
  that did not take it**, a port that refused it among them. Offering a node there is the app's call, so node_graph asks
  `diagram_hit_at` and offers one on the ground alone: a person who let go over a port aimed at that port.
- **The clipboard's bytes are each node's kind, settings and curve.** A paste rebuilds them under the new ids.
- **The look is a style file** of its own, `assets/substance.pdoc`, written in the theme's tokens, so the graph
  follows every preset. The kinds' colors and the headers' accents are the app's word, over the look.

**`examples/schematic`** is the view as an electronics schematic, and the router's consumer. Its parts are thirteen
IEC symbols of its own - a resistor, a capacitor, an inductor, a diode, an LED, an NPN transistor, an op-amp, ground,
a supply, a battery, a switch, a fuse and a light sensor (an LDR) - SVG files drawn on a grid of 10 in `symbols/`,
baked whole by `pyco_add_icons(schematic NAME schematic DIRECTORIES ...)`. The library ships no symbol. The
circuit it opens is a night-light: a light sensor against a fixed reference on an op-amp comparing them, no
feedback, which lights an LED in the dark.

- **A part is a symbol** (`diagram_node_options_t::figures`), its footprint the symbol's box turned, its pins `at` ports
  where its drawing ends its leads, so every pin stands on the grid at every turn. Its designator and value are
  `diagram_label`s, upright.
- **The wires are orthogonal and the router's** (`overlaps.wires`): routed round the parts, two nets pulled apart, a
  hop where two cross and a dot where one parts (`hops`, `dots`), and on a worker of the app's `jobs` where a routing
  is too large for a frame.
- **R turns and X mirrors, through an item of the app's round the view** that names the chords: the view's own
  chords route first, innermost first, and these reach the app after them. R turns each selected part a quarter about
  its middle, its corner put back on the grid; X mirrors each left to right as it stands - the mirror is made before
  the turn (`place`), so it is the turn given back and the mirror flipped. Each is one group of the history,
  `set_turn` and `move` together.
- **A click on a wire selects its net**: a selection that is one wire alone is widened by the app to `net()` of it,
  then `select` - which passes over the pins. No door of the view's: the app's word on `selection_changed`.
- **The probe is the app's tool** (`tool = app`): a press on a wire puts a marker there (`begin_diagram_marker` with the
  wire and its `along`), naming its net - a power symbol's value where the net holds one, else its first pin by
  designator. It rides its wire through a drag wherever it is declared: a routed wire's route is its records', which
  a held move changes at `begin_diagram` before anything is placed. Dragged, it slides along the wires by
  `diagram_hit_at`.
- **The pen** is the view's (`tool = wire`), taken up by W or the toolbar's Pen and put down by
  Escape - a drawing under way takes the first Escape itself. A wire drawn with it is a run, standing where it was put
  down and kept square as a part moves. **A wire's menu** (a right click on one) keeps an orthogonal wire's route as
  the router drew it - `diagram_wire_route`, then `diagram::own` through its corners - or routes a run again
  (`diagram::release`), each one step of the history.
- **Guides**, on by default and the toolbar's Guides: a part dragged lines its pins up with
  another's, the grabbed part's pins being points that meet the other parts' pins and the joints in view; and the
  pen's next point lines up with a pin's line, so a straight wire into a pin is a click and a click.
- **The look is a style file** of its own, `assets/schematic.pdoc`, in the theme's tokens: the ground the window's
  own, dotted; the symbols in the theme's text, the labels quieter; the wires and the dots in its `success`.

**`examples/flowchart`** is the view as a flowchart of an order through a shop, and the shaped nodes' consumer. Its
twenty shapes use every ISO 5807 outline - a start and two ends (pills), the cart read in and the tracking sent out
(data), three decisions (diamonds), processes, an alternate process, a back order (a predefined process), the tries
counted (a preparation), the invoice (a document), the order stored (stored data) and an off-page connector A in
each of its two columns (an ellipse).

- **A shape is a node with an outline** (`node_description_t::outline`), drawn round its words (`title`). The app
  holds each kind's width (`diagram_node_options_t::width`), so a column stands straight and long words wrap and the
  shape grows down round them; its record takes the footprint exactly. A decision's and a terminator's fill is the
  app's accent, the theme's `warning` and `success`.
- **Ways in and out on the outline**: a way in on a shape's top, a way out on its bottom, a decision's two more on its
  sides at its vertices - `spaced` ports, `place()` meeting the outline where the side's middle line does.
- **The wires are right-angled and the router's** (`overlaps.wires`, `hops`, `arrow`): routed round the shapes with a
  hop where two cross and an arrow at each way in. A decision's branches are **the app's words kept by wire** - "Yes",
  "No" - drawn as markers (`begin_diagram_marker`) a short way along from the decision, beside the wire, in the look's
  `flowchart.branch`; a marker rides its wire through a drag.
- **Its edits**: add here from the ground's menu, a double click on the ground or a wire let go over nothing - which
  comes connected, below the point from a way out, above it from a way in; a double click on a shape renames it in
  place (`activated`, then `diagram_rename`); a shape's menu changes its outline (`set_outline`, with the kind's width
  and its middle kept, a decision given its side ways out - one group); a wire's menu sets its branch. One history
  holds the view's groups and the app's own steps - a shape's words, a wire's branch - beside them, as node_graph's
  parameters are. A copy, a paste and a duplicate carry each shape's words and the branches of the wires the copy
  holds whole in the app's bytes (`meaning`), found again by their ends.
- **Guides and arranging**: guides are on by default (the toolbar's Guides), so a shape dragged
  lines its edges and middles up with the shapes about it and keeps a row's gaps. The toolbar's Arrange and a shape's
  menu offer Align (left, centres, right, tops, middles, bottoms) and Distribute (across, down) on the selection -
  `diagram_align` and `diagram_distribute`, each one step of the history.
- **What it leaves undone**: a way in sealed by the shape standing over it - its lead's far point on the seam between
  its own shape and that one - is reached by the wire from that shape alone (`docs/diagram.md`, the router's corridor
  rule). "Cancel the order", right under "Under three tries?", is one, left for the crossing minimiser.
- **The look is a style file** of its own, `assets/flowchart.pdoc`, in the theme's tokens: a plain ground, the shapes on
  the raised background with the theme's border, the wires and the branches' words in its quieter ink.

## Motion

A number that remembers where it was and walks toward where it should be:

```cpp
ui::animation_t opening = ui::animate(builder, ui::id(builder, "panel"), open ? 1.0f : 0.0f, points(0.18f));
```

That is the whole of animation here. There is no animation system, no timeline, no list of running
tweens and no second clock. A caller computes a number at the top of a frame and declares itself
with it, exactly as it declares itself with a color - which is what an immediate-mode tree makes
possible and what a retained one needs a tween library to fake. Nothing is registered, nothing is
started, and nothing can be leaked: **the entry behind a value is dropped as soon as nothing asks
about it**, so an animation nobody reads is not running.

```cpp
float32_t t = ui::animate(builder, panel_id, open ? 1.0f : 0.0f).value;
if (t <= 0.0f)
{
    return; // fully closed: declare nothing
}
ui::begin_box(builder, {.id = "panel",
                        .position = ui::position_t::absolute,
                        .offset = {0.0f, interpolate(24.0f, 0.0f, t)},   // rises into place
                        .style = {.fill = theme.surface, .opacity = points(t)}});
```

One animated number driving several fields is the pattern to reach for: it is one entry rather than
three, and the parts cannot drift out of step.

### The two integrators

- **`animate(builder, id, target, duration, easing)`** eases toward the target. Re-targeting eases
  from wherever the value has reached, which is right for a ramp and is not physical: an
  interrupted motion restarts its curve rather than keeping its speed.
- **`spring(builder, id, target, {stiffness, damping})`** - a `spring_t`, `{}` the theme's `motion_spring` - keeps
  velocity across a re-target, so a
  target changed mid-flight carries the motion's speed into the new one and settles with the
  overshoot that reads as weight. Frame-rate independent by substepping at a fixed step.

Both answer an `animation_t { value, settled }`. **`settled` is not decoration**: it is what says a
caller may stop declaring something (the `if (t <= 0.0f) return;` above), and it is what makes an
app-side sequence a chain of `if (first.settled)` rather than a mechanism.

The **first** call for an id answers with the target, settled, and animates nothing: an element
appearing is where it belongs and does not fly in from zero. `first_frame(builder, id)` - was there
no element with this id last frame - is how you ask for an entrance instead.

**A value that begins to move in a frame begins at nothing.** A frame's delta is the time that
passed *before* it, so it is added only to what was already moving when the frame began. A value
at rest that is given a target answers where it was, unsettled, in that frame, and takes the whole
of the next frame's delta; one already in flight goes on taking it whatever it is retargeted to,
or a value retargeted every frame would never move. It is what makes an animation the same
whether the frame that begins it came a sixtieth of a second after the last or a minute after it:
a program that waits for a reason to draw (`application::pacing_t::on_demand`) wakes with a delta
at its clamp, a tenth of a second, which is longer than a control's whole ramp - added in the
frame a leg began, a press on a button the pointer had rested on had no ramp at all. The same rule
holds of everything the core animates for itself, clock by clock: a control's state, a layer's
exit when Escape or a press outside dismisses it (one closed from declaration lands at `end` and
is running from there), a wheel's eased notch (`scroll_to` from declaration begins after the
frame's step, and the next frame's is its first), an element easing into its place, and the two
clocks of the scroll at a container's edge under a drag.

**And a value takes the frame's delta once.** The first call for an id in a frame steps it; a
later call in that frame - a second reader of one number - is answered, may give another target,
and steps nothing.

### Curves

`easing_t` has three doors: the standard `easing_kind_t` set, a **cubic bezier** with the two
control points exactly as CSS writes them, and a **function pointer** with `user_data`, so the
library can never be the reason an app cannot have the motion it wants. `easing_t{}` is
`automatic`: the theme's curve, and `out_cubic` where the theme sets none. `easing_evaluate` is
public, which is what a curve plot draws.

### Sizes

A size the caller knows animates by easing the number - `.height = fixed(animate(...).value)` is
one solve at that height and has always worked. A size derived from the **content** is
`revealed(fraction)`: solved as `fit`, occupying that fraction of it and clipping, so the children
are laid out at their natural size and nothing shrinks or re-breaks.

```cpp
begin_box(builder, {.id = "section", .height = revealed(ui::animate(builder, section_id, open ? 1.0f : 0.0f).value)});
```

An expander, with no natural height for the caller to measure and no frame of lag, because only the
solve knows what `fit` came to. It is honest on a height and not on a width, and the asymmetry is
real rather than an implementation limit: a width decides line breaking, so a partial one re-breaks
every paragraph inside it and the words move, while a height decides nothing about the content's
own layout and a partial one is a clip. A `revealed()` width records a diagnostic and is read as
`fit`.

### Blending two looks

`interpolate_paint` and `interpolate_style` sit beside `merge_paint` and `merge_style`: merging asks
which of two applies, blending asks what is halfway between them. Continuous fields blend - every
color, every length, the radii, the shadow, the opacity - and identities do not: a face, a texture,
an image's source region, its slices and its fit modes, a gradient's run of stops and a gradient's
geometry of another kind are taken whole from the nearer end, because half of one texture is not a
texture and two runs blended would be a third run with nowhere to keep it. Two two-color gradients
laid the same way are the exception that is not one: their colors and their axis both blend, the
axis resolved to its kind's default placement first where either end left it zero. A field unset at
one end blends from zero (a color from zero alpha), so a border that appears grows into its width
rather than arriving whole - except **a gradient's run**, which arrives whole at the halfway point:
fading it in would need a copy of its stops at a lower alpha, and there is nowhere to keep one.

### Layers arriving and leaving

A floating layer fades in when it opens and out when it is dismissed, per kind: a popup and a menu
also grow a little out of their anchor's corner on the way in and do *not* shrink on the way out (a
shape drawing itself back in reads as an undo, and what happened was a choice being made); a tooltip
rises a few points; a modal fades, and does not travel, because its dimmed page is an item inside
the same root and anything that moved the sheet would move the dimmer with it. The dim **wash**
fades with the sheet: it is drawn by the renderer beside the layer's tree rather than as an element
inside it, so it takes no part in that tree's opacity and is handed the layer root's own - without
which the sheet fades under a wash that does not, and a dismissal reads as instant however
carefully the sheet goes. An overlay is no layer and never animates - what follows the pointer, where
a ramp is lag, is declared (`begin_overlay`). An exit is shorter than an entrance, because a person
dismissing something has already decided.

A leaving layer is also innermost to nobody and makes nobody else non-innermost: `is_innermost_layer`
skips it exactly as it skips a tooltip, so the layer beneath goes on owning its Escape and Enter
from the moment of the dismissal rather than from the end of the fade.

Closing a layer that is **already** on its way out does nothing: it is not a second dismissal and
never a removal. That matters because two closes in one frame is ordinary - `dialog_buttons`
closes the modal and hands back the answer, so acting on that answer by closing it is the obvious
thing to write, and Escape and a backdrop press are closed by `begin_modal` and closed again by
`dialog_buttons` to report them.

**A layer on its way out is a picture.** Everything else about it changed at the moment of the
dismissal rather than at the end of the fade: `is_open` answers false, it is hit-tested by nothing,
it blocks nothing, it is not the innermost layer, and its keyboard has already gone back. The one
thing it still does is draw - which is why `begin_floating` and `begin_popup` go on answering true
while it leaves. **Those are two different questions**: ask `is_open` whether a layer is open, and
ask `begin_popup` whether to declare its content.

Two consequences worth knowing. An exit falls from wherever the entrance had reached, so a layer
dismissed a moment after it opened goes at once - it was barely there. And a layer the app stops
declaring is removed at once with no exit at all, because there is nothing left to draw one with;
if you want an exit, keep calling `begin_popup` and let the core decide when it is done.

### Scrolling somewhere

`ui::scroll_to(builder, id, offset, duration)` is `set_scroll_offset` eased, and with motion off it
*is* `set_scroll_offset`. **Any input on that container cancels it on the frame it arrives** - a
wheel, a thumb, a track press, a drag - leaving the offset where the animation had reached and
applying the person's delta from there. An animation that runs into the end of the content stops
there rather than pulling against the clamp for the rest of its duration.

**A swipe and its glide belong to what the swipe's first wheel went to**,
as a pinch belongs to the item it began on: routed afresh at every frame, a glide under a pointer
that has moved on scrolls whatever it now lies over, and one that reaches a list's end walks out
into the page around it. The walk picks the target in the first frame of a swipe that anything
takes (`application::event_t::wheel_gesture`), and every later frame of that swipe goes to it alone
- and outward from it only as far as the item around it that takes what it declines
(`item_options_t::wheel_overflow`), the same surface: a sheet's pane and the shell that scrolls on
past its data. A container at its end stops the swipe there. No end is ever told - SDL drops the
lift and the glide's end - so what ends it is the next swipe, a wheel that is no swipe's (a notch:
the person reaching for the wheel), a press and lost input, which stop the rest of it as a click
stops a native glide, and its target going. A swipe that went to an item as a zoom, under a
modifier the item asks for, zooms by its fingers and its glide goes nowhere. A frame holding two
swipes goes where its last does.

**A swipe keeps to one axis**, and the lock is the gesture's, not the container's:
decided once its own travel reaches `WHEEL_AXIS_LOCK_TRAVEL` points, within `WHEEL_AXIS_LOCK_ANGLE`
of an axis it is that axis alone for the swipe and its glide, past it both - as AppKit's scroll
views and VS Code's editor keep to the predominant axis. Before the decision each event keeps to its
own larger axis (a tie down), so nothing is held back and nothing drifts - the cost being a free
diagonal swipe's first few points along one axis, which nobody can see. A wheel that is no swipe's
keeps to each event's larger axis, which on every platform but macOS is every wheel. Every container
the walk meets is offered the axis kept, one that scrolls one way as much as one that scrolls both,
and one that takes nothing of it is walked past: a sideways swipe over a list that scrolls down
moves nothing in the list and goes on to what scrolls sideways around it - a strip of lists paged
sideways - and a downward swipe over a waveform goes on to the page. `box_t::free_pan` is a surface
panned rather than read - the canvas, a grid's panes - where the wheel goes the way the fingers do;
and an item that takes the wheel is handed it as the OS reported it, always.

`box_t::smooth_wheel` eases a **notched** wheel's steps. A trackpad's precise deltas are never
touched: they are smooth already, and easing them adds lag to a gesture a person's fingers are
still making. Which is which is the event's `wheel_source` where the platform says (macOS) and,
where it does not, an inference that needs two signals to agree - the delta is a whole number of
notches, and no fingers are on a trackpad - the one answer `item_options_t::wheel_notched` reads
too (the wheel's gate, under "The tree" above). It is a property of what is being scrolled rather
than of the preset, so it is on the box: a long document wants it, a list of sixteen menu rows does
not, and a chart that reads the wheel as a zoom must never have it.

### Lit runs

`text_options_t::highlights` (with `highlight_count`) lights bytes of a text leaf in `highlight`, the theme's `accent`
when unset: a fuzzy match's letters, straight from `text::fuzzy_score`'s spans, or a find's ranges.

```cpp
text::match_span_t spans[8];
uint32_t count = 0;
if (text::fuzzy_score(name, query, text::FUZZY_PATH, spans, 8, &count) != text::FUZZY_NO_MATCH)
{
    ui::text(builder, name, {.truncate = text::truncate_t::middle, .width = grow(), .highlights = spans, .highlight_count = count});
}
```

- **One paragraph, one shaping:** the layout is the same lit or not. Only the glyphs' paint changes.
- **The spans** are bytes of the text, sorted by `begin` and apart, `text::match_span_t` as the scorer writes them.
  - A span is widened to the graphemes it touches, so a cluster is never half lit.
  - One past the text's end is cut to it, and an empty one is nothing.
  - Spans out of order or overlapping are a caller's bug. They are said once (`diagnostic_kind_t::invalid_text_runs`),
    and the text is drawn unlit.
- **A glyph is lit when any byte it stands for is.** A glyph stands for the bytes from its own up to the next drawn
  glyph's. So:
  - a ligature is lit by any letter it draws;
  - a truncation's ellipsis is lit by any byte it hides. A path cut in its middle shows that a matched folder letter
    lies under the mark.
- **Wrapped**, a run is lit on every line it reaches. **Revealed** (`reveal`), a lit glyph fades as any other.
- The case is `ui_text_highlights`.

### Text arriving

`text_options_t::reveal` is how much of a string is drawn, 0..1 of its graphemes. The layout is
always the **whole** string's - the element's size, its wrapping, its alignment and its truncation
do not change as the fraction moves - so text arrives into a box that was already the right size
and nothing beside it reflows. That is the entire difficulty of a typewriter effect, and only the
core can measure one thing and draw another.

It is a fraction and **not a timer**: you animate it, with `ui::animate` or with a value tied to
voice playback, a simulation, or a key being held. `reveal_fade` fades in that many graphemes at
the leading edge, which is what makes it read as text arriving rather than as a string being
retyped. The cut is on grapheme boundaries, never bytes or glyphs. Hit testing and selection are
over the whole string: what is not yet drawn is still there, and someone clicking ahead of the
reveal is asking for the text.

### An element the solve moved

`box_t::motion` (`motion_t { enabled, duration, easing }`) eases an element from where it was last frame to where the
solve now puts it: a list
reorders and its rows slide, a panel opens and its siblings glide aside. It needs an `id` - an
element without one has no identity across frames - and it moves the element's **origin** only.

Position and not size, deliberately. The element is solved at its real rectangle and *drawn* through
a translation, so its children are placed at the final size, its text is broken at the final width,
and the subtree is solved exactly once. An interpolated size would re-solve it every frame at a size
nobody asked for and move a target while a person is aiming at it. A size the caller states eases by
easing the number; a height derived from the content is `revealed(fraction)`.

Three rules make it correct rather than merely pretty:

- **The pointer hits where it is drawn.** The offset goes into the position the solve places with,
  so the rectangle, the clip and the hit test all agree with the picture.
- **An element that just appeared does not fly in.** No previous place means no motion. Where a
  thing comes *from* is a design decision and the solve has no opinion about it; `first_frame` is
  how you ask for an entrance.
- **An element that moved because its container scrolled has not moved.** The previous place is
  remembered in the nearest scroll container's own content space, so scrolling is invisible to this
  and reordering is not.

An element undeclared for a frame is new when it comes back - a dock tab switched away and back, or
a row a virtual container recycled, must not cross the room to get to its place.

### The theme, and turning it off

`theme_t::motion_fast` / `motion_normal` / `motion_slow` are how long the library's own motion takes
and `motion_easing` / `motion_spring` are its curve and its spring - part of a preset's character,
and they round-trip through the `.pdoc` theme file like every other token (the curve and the spring
do not: an `easing_t` carries a function pointer, which is not a thing a text file can name).

**`ui::set_motion_scale(context, scale)`** multiplies every duration, and **a scale of 0 is not a
very short animation: it is the code that exists without motion at all**, taking no entry and
settling in the frame it is asked. That is what makes reduce-motion honest rather than merely quick,
and it is what keeps a golden image from reading the clock - an animation being a clock by another
name. It is on the *context* and not in the theme on purpose: it is a person's setting rather than a
preset's character, and `set_theme` replaces the token set whole, so a token there would be undone
by picking a different theme. **A change of the scale asks its own frame**, of
every member of the context's group: since a diagram's flow - still at 0, moving above it - the scale
changes what a frame draws and not only how a clock settles, so the frame that shows it is asked by the
change. The same scale again asks nothing.

`ui::delta(builder)` is the frame's elapsed seconds, **clamped**, which is what an app integrating
something of its own should use in preference to `application::delta_time()`: a hitch - a level
load, an alt-tab, a breakpoint held - hands the next frame a delta of seconds, and an unclamped one
detonates every spring in it. It is the time since the last frame the context ran, whatever was
going on in it: after a rest it is the clamp, and what an app begins to move in such a frame
begins at nothing, as the library's own values do - the delta belongs to what was already moving.

Motion is safe to use from a subtree built on a jobs worker: the values live in a table of their own
behind a lock of their own, because `animate` has to write while it answers. **And a builder
carries the clock it was begun under** - `time`, `delta`, the scale and the motion's scale, taken
once at `begin` or `begin_subtree` - so a part reads nothing of the context while the main thread
goes on. A part begun between two frames is for the next and steps what it animates by the *last*
frame's delta, the next one's not being known until it begins; `set_motion_scale` reaches a part
begun after the call, and the frame's own builder at once. **A frame reads one theme from `begin` to
`end`, its parts with it**: a part copies its frame's theme where it is begun - the one a `set_theme`
requested, for a part begun between two frames - and its motion's defaults are that copy's. **A part
begun ahead of its frame** - between two frames, or inside `begin` before its input is resolved -
**declares nothing that reads input**: what the resolve answered is the last frame's while the next
`begin` writes it, so an item's results, `interaction` and `element_result` answer nothing there and
say so once (`part_read_ahead`). Boxes, text and what animates are what such a part is for.

A value on its way asks for the frame it needs, so a tool that waits for a reason to draw is given
one for as long as anything moves: "When a context next needs a frame", under **The engine**.

## Several windows: a share group

A ui context is one window. What makes a panel the same panel in whichever window declares it -
its scroll offset, its code view, its tree's state, the app's named styles and pictures, the theme
- is the application's and not the window's, so the contexts of one application's windows can hold
it together: **`description_t::share`** names a context whose group the new one joins.
A group has one state store, one set of registries (named styles, images, gradients, faces,
sheets), one text context - another `text` given beside `share` is refused, a face being a handle
of one text context - one theme and one motion scale, each set through any member. Each context
keeps its frame, scale, events, focus, layers, motion tables, inspector and render; and **each
resolves the named styles' sprite fills at its own scale**, so a window on a Retina display and one
on a display of density 1 draw one skin at two scales and neither moves the other's.

Two rules are what a group asks of its app, each said where it is broken. **One frame of a group is
open at a time**: `begin` while another member has its frame open is refused. **A part of a grouped
context is begun inside its own frame**, between its `begin` and its `end`; one begun between two
frames is refused. The store has no lock and hands out pointers into its entries, and one frame at a
time is what orders every write of it against every read, as one context's frame always did.

**A store entry belongs to the context whose frame last declared its id**, and that context sweeps
it. A thing that moves to another window - declared under one `box_t::id_root` in either, so that
its subtree has the same ids there - is declared by the window it arrives in and changes hands at
that frame's end, its state with it. An entry its window stops declaring is kept until every other
member has ended a frame, one of them perhaps being the window it moved to, and goes after that: so
a member the app leaves out of its frames holds such an entry until it runs. A mark asks its owner
for one frame, as a drop does. **Every member but the group's maker has a seed of its own**
(`frame_seed`), so what each window declares at one path - its toolbar, its statusbar - is that
window's; a modal's name and the game family's dialogs are folded with it too. An id declared by
two windows at once is the caller's mistake, one entry written by both, and is said as a
`duplicate_id` where it comes back. A grouped context destroyed hands what it owns to the group's
oldest context, to keep for a round. **A payload drag crosses between the group's windows** (Drag
and drop, "Between the windows of a share group"), and **one dock is shown across them**, a space a
window (Docking, "One dock, several spaces"). `request_group_frame(builder)` asks every member for a
frame, for a change another window draws differently and no input of its own brings. A context in
no group - and a group shrunk to one - is none of this.

## The theme: tokens, not a style sheet

`ui::theme_t` is the whole look:

- **Light or dark** - `light`: true for a light theme, dark words on a light page; false
  for a dark one. Each preset says it once, beside its page (`light` and `tiniri_light` are light),
  and the editor's and the grid's marks read it - so does an app that picks a color of its own
  where one value cannot serve both, a brand mark's say. **Zero is dark**: a light theme built from
  `{}` sets it. It says what the page is, not what a fill wants: ink on a colored fill (a button,
  a bar, a slice) is still chosen by that fill's own luminance.
- **Colors by role** - not by widget. `background` (window body), `background_recessed`
  (chrome: title bars, wells, a statusbar), `background_raised` (popups, menus, tooltips),
  `toolbar_background` (toolbars, an in-content bar; alpha 0 -> `background_recessed`),
  `table_stripe` (odd rows of a striped table; alpha 0 = the theme opts out of stripes),
  `surface` / `surface_hovered` / `surface_active` (text inputs, checks, stock frames at rest /
  hovered / pressed), `button_surface` (+ `_hovered` / `_active` / `text_on_button_surface`) -
  the neutral button fill, kept apart from `surface` so a plain button can read differently
  from a text input,
  `border` (control edges, and the outline of every floating layer - popup, menu, tooltip,
  modal), the quieter `divider` (separators and splitters only: every preset sets it to
  `background_recessed`'s value so a splitter melts into the chrome strips, which is why a
  floating layer must not borrow it - on a light preset `background_raised` *is* the page
  background, so that outline is the only thing separating a popup at all),
  `chrome_border` (the chrome/content boundary: every
  strip's content-facing rule, the top edge of a dock's divider between two rows, and the selected
  dock tab's outline; alpha 0 = flush chrome),
  `text` / `text_muted` / `text_disabled`,
  `text_on_accent` and `text_on_danger` (kept apart: a theme may want a dark label on a
  light accent and a light one on its red), `accent` (+ hovered / active: the one main action of a view),
  `danger` (+ hovered / active: destructive actions), `success` / `warning` / `error`
  (status foregrounds and badge fills), `link`, `focus_ring`, `selection`, `selection_inactive` (a text
  selection where typing does not land - its element has not the keyboard, or its window is behind
  another - drawn so as macOS draws an unemphasised one; unset, it is `selection`), `guide` (alignment feedback while
  a gesture is held or a drawing is under way - the diagram view's guides; every preset sets a quiet translucent hue
  chosen by eye on its canvas, the alpha part of the token as `shadow`'s is - Light's and Tiniri Light's a deep violet
  at a fifth, Dark's and One Dark's a soft one, Tiniri Dark's and Default's their own text at 15 % - and a guide
  `DIAGRAM_GUIDE_WIDTH`, a point, wide carries what the contrast does not; unset, it is `danger`, opaque), `shadow`.
- **Metrics** in points at 100 %, multiplied by the window's content scale when applied.
  `control_height` is the size knob and the first key in a theme file: buttons, split buttons,
  button groups, the tag field, avatars, the check / radio / toggle boxes and the tag chips are
  all sized from it, and so is every field's frame - so one value resizes the whole control set
  and everything stays on one row height (0 -> font size + 8).
  The rest: `corner_radius` (controls, and the popups whose rows are control-sized),
  `corner_radius_large` (windows and modals), `border_width`,
  `focus_ring_width` (2 in every preset, drawn in the `focus_ring` color for keyboard focus
  only; 0 turns it off), `divider_width` (the pane and dock splitter's band, the look alone - it
  is grabbed over `DIVIDER_GRAB_WIDTH`, a matter of aim and so configuration; 0 -> 3),
  `padding_x` (frame padding; buttons widen it 1.75x),
  `tab_padding_x` (inside a dock tab button; 0 -> 1.6 x `padding_x`), `spacing_x`, `spacing_y`.
  `large_menus` is a flag beside them: false - every preset's, and `{}`'s - draws every menu at the small control
  size, true at the control size of the place it is declared (the menus paragraph above).
- **Typography**: `font_size` (0 -> the context's) and `heading_size` (0 -> 1.4 x).
- **Code**, as two groups of the theme rather than loose tokens, so a theme file
  sections them: `theme.syntax` is one color per `text::token_kind_t` a theme distinguishes -
  `keyword`, `type`, `function`, `variable`, `field`, `constant`, `number`, `string`, `escape`,
  `comment`, `operator_token` (the theme file's key is `operator`), `punctuation`,
  `preprocessor`, `attribute`, `error`; every other kind is drawn in `text`. **Every preset sets
  the whole group**, because a theme that ships without one draws code in one color.
  `theme.editor` is the code view's own: `background` ({} = `background`), `gutter` ({} =
  `background_recessed`), `line_number` ({} = `text_muted`), `line_number_active` ({} = `text`),
  `current_line`, `indent_guide` ({} = `divider`), `whitespace` ({} = `text_disabled`),
  `bracket_match` ({} = `surface_active`), `find_match`, `find_current`, `word_highlight`, `hint` ({} =
  `text_muted`) - the ones with a fallback are left unset by the presets on purpose, so a
  partial theme file still reads.

`set_theme(panel, theme)` takes effect at the next `begin`, so a frame is declared against one
theme from beginning to end and a theme switcher drawn inside the frame changes the frame after
it. The presets:

| preset | what it is |
|---|---|
| `default_theme` ("Default", preset 0) | what a zero-initialised `description_t` gets. pyco base's own palette - its chrome is *lighter* than its panels, the reverse of the VS Code themes - with a grey accent, a light blue for links and focus, and its metrics: 32 pt controls, 4 pt rounding, flat |
| `dark` | monochrome: neutral greys in the spirit of Godot's editor theme (whose base is a flat `#292929` with no blue cast). The *secondary* button is the light one and `primary` a mid grey, so emphasis comes from value rather than hue. The accent stays mid grey rather than going darker still - it also fills on-toggles and accent badges, and anything near `surface` would leave an on toggle looking like an off one. Only the semantic roles (danger, success, warning, error) stay colored |
| `light` | the "Light Modern" twin |
| `one_dark` | Atom's One Dark, ported from the Obsidian "Border" theme's preset: `#282C34` ground, `#528BFF` accent |
| `tiniri_dark` / `tiniri_light` | Tiniri, from the Obsidian "Baseline" theme: warm greys, a muted teal accent, brick red for destructive actions |

Ported themes map their source's roles onto pyco base's almost one to one - `background-primary`
and `-secondary`, `interactive-normal` / `-hover`, `text-normal` / `-muted` / `-faint`, and the
accent - so a theme published for Obsidian is largely a transcription job.

**Largely, and not wholly: a preset owes a control three things its source may not have promised**,
and every preset is held to them as numbers (`test_ui_theme_presets`):

- **The words a preset names for a fill read on that fill in every state the fill has** - a
  contrast of 3 or more for `text_on_accent` on `accent`, `accent_hovered` and `accent_active`,
  for `text_on_danger` and `text_on_button_surface` on theirs, and for `text` on the three
  `surface`s (with `text` at 4.5 and `text_muted` at 3 on the three backgrounds). The usual way to
  fail it is a hover that goes *toward* its own words: a dark theme lightens a fill under the
  pointer, which is harmless where the fill is dark and loses white words on a bright one. Where
  it would, the hover goes the way the press goes instead - halfway from rest to pressed - which is
  what One Dark's accent, Tiniri Light's accent and Tiniri Dark's danger do, and near what Light's
  accent always did.
- **A control at rest is not the ground it stands on**: `surface` and `button_surface` are told
  from `background` and from `background_raised`, because a control is put on both - a field in a
  dialog, a button in a popup. One Dark's raised layers stand on the page's own color for this
  reason, as Default's and Light's do and as a modal does in Obsidian itself: the layer's `border`
  and its shadow are what separate it, and a control on it looks as it does on the page.
  `background_recessed` is not asked - a chrome strip's buttons are ghosts at rest, by design.
- **A fill's three states are three colors**: hovered is not rest, and pressed - which is also
  what a selected row is filled with - is not hovered.

The loader holds a theme file of an app's own to none of this; it is what to measure before
shipping one, and the case is thirty lines to copy.

`theme_tokens(preset)` returns a preset's tokens to start from; `theme(panel)` returns
what is currently set.

## Theme files (`.pdoc`)

A theme round-trips as one `theme` record, one attribute per token - colors are
`r, g, b, a` like everywhere in the document format, metrics are numbers:

```
theme
- control_height: 40
- accent: 0.85, 0.45, 0.1, 1
```

Metrics are written first, `control_height` at the top, because that is the value most worth
reaching for: raising it grows every control together. Then `light`, the format's
`true` / `false`, saying what the colors after it are:

```
theme
- light: true
- background: 0.99, 0.99, 0.99, 1
```

A file without `light` - an older one - keeps the value of the theme it is loaded
over, as every key it lacks does: load it over its own preset, or the current theme, and a light
file stays light. A value that is not `true` / `false` fails the load whole, as any key of the
wrong kind does.

A theme file may also carry `gradient` records - named runs of stops a style's paint can name. The
context's `theme_load(context, path)` registers them (after the whole file has read) and
`theme_save(context, path)` writes back the ones that came from a theme file; the context-free
`theme_load(path, &theme)` has nowhere to put one and passes over them. See "Gradients".

### `style` records: the skin, in the same file

A theme file has two halves. The `theme` records above are the **tokens**; `style` records are the
**skin**, and `styles_load(context, path)` reads them into the very table `set_style` fills. It is
a serialisation of `named_style_t` and adds nothing code cannot say, exactly as the sheet document
is a serialisation of `sheet_t`. The two loaders ignore each other's records, so an app that wants
both calls both.

```
style "game.button"                       # the base
- fill: sprite, "adventure/button_brown"
- text: "#3a2a10ff"
- face: "kenney-future"                   # a register_face name
- font_size: 14
- corner_radius: 4                        # one value, or four

style "game.button hovered"               # a variant: only the fields that change
- fill_tint: "#ffffffcc"

style "game.panel"
- fill: sprite, "adventure/panel_brown"
- fill_center: tile                       # stretch | tile

style "game.text.title"
- text: gradient, "#fff0c0ff", "#d0a040ff", 0, 0, 0, 1
```

A **paint value** is a color (a quoted hex string, or four numbers as every color in a `.pdoc` is
written), `token, <name>[, <opacity>]` - a color of the theme (below) -
`gradient, <from>, <to>[, <kind>][, <sx>, <sy>, <ex>, <ey>]` (the kind `linear`, `radial` or
`angular`, linear when it is left out), `gradient, "<name>"[, <kind>[, <sx>, <sy>, <ex>, <ey>]]` - a
run a `gradient` record declares - with the points left out meaning the kind's default placement,
which is also how a save writes zero points - `sprite, "<sheet>/<sprite>"` - whose
region, insets and fits come from the sheet `register_sheet` recorded - `image, "<name>", <x>, <y>,
<w>, <h>[, slices, <l>, <t>, <r>, <b>]` for an app with no sheet document, or `none` (a transparent
fill, which is *set* and therefore different from saying nothing). An `image` form's density is the
one its name is registered with - a `-double` sheet's 2, 1 for `register_image` - a density being a
fact of the picture as its texture is. `fill_tint`, `fill_center`,
`fill_edges`, `fill_scale` (device pixels a source pixel), `fill_density` (a positive number: the
source's pixels per point), `fill_texel` (a positive number: a pattern's texel in points, drawn
exactly at the scale it is drawn at - the scale-free way a skin says a tiled fill) and
`fill_rotate` set one sub-field of a paint, which is what
`merge_paint`'s per-field rule exists for, and `border` and `text` take the same value grammar and
the same `_tint` suffix. `fill_rotate` is `90`, `180` or `270` - degrees, because that is what a
person writing a skin means by a turn - and `fill_sampling` is `linear` or `nearest`, `automatic`
being said by leaving it out. A variant that says only one of these is written back as only that,
never with a tint it did not have.
The other keys are `face`, `font_size`, `icon_size`, `opacity`, `border_width`, `corner_radius`
(one number or four) and `shadow` (blur, offset x, offset y, spread, color).

**Three things about the grammar are the document format's rather than a preference**, and all
three differ from a first sketch. A record header is `type name` and nothing more, so
a variant's state rides inside the **quoted** name (`style "game.button hovered"`) - and the quotes
are not optional either, since a style name has a dot in it and an unquoted name must be an
identifier. An attribute key is a strict identifier, so a sub-field is `fill_tint` and not
`fill.tint`. And `#` opens a comment outside a string, so a bare `#rrggbbaa` *is* a comment: a hex
color is quoted, and four numbers are accepted too. Written back as hex, which is what a person
pastes.

`register_face(context, name, face)` pairs a name with a face the app loaded, the twin of
`register_image` - a font is the one thing a style refers to that is neither a color nor a sprite.

A file is **additive**: the names it carries are replaced, every other name is kept, and a name
that has gone from the file is kept too - removing a skin is `set_style(name, {})` from code, which
is the one direction a loader cannot guess. Each name is applied in **one** `set_style` with its
variants, gathered after the whole document has parsed, so a frame sees the old style or the new
one and never a base without them. An unknown sprite, image or face name, a variant with no base, a
sub-field on a paint that is not an image, an unknown key or an unknown state is an `error()`
naming the line; that record is skipped **whole** rather than half-applied, every other record is
loaded, and the call returns false.

And a fill that came from a sprite keeps referring to the **sheet**. It is **derived** from three
things: the sheet registered under the name, the sprite in it, and the words its record said - and
not from a scale, which the paint says as its sheet's density and the emission applies at whatever
scale it draws at. The words are the sub-field lines after the `fill` line -
`fill_tint`, `fill_edges`, `fill_center`, `fill_scale`, `fill_density`, `fill_texel`, `fill_rotate`
and `fill_sampling` - and they are all a sprite fill keeps as its own. Everything else - the picture,
the region, the insets, the sprite's own fits and the density - is worked out again from the other
two whenever one of them changes: at the load, and when that sheet is registered again under the
same name (another texture, a `-double` sheet, a re-read document). The pixel scale is the scale it
is drawn at over the density, whole and rounded down, so a skin loaded on a Retina display and
dragged to a plain one draws a texel to a device pixel from the frame it arrives, and one inside a
zoom draws at the zoom's scale. The records are the group's and hold no scale, so every window of a
share group draws them as they are, each at its own. All of it happens at those moments rather than
inside `theme_style`, which a control asks every frame for every state. A sub-field said *before* its `fill` line is the fill's to replace, since the lines are
read in file order against the paint the record has so far; and a style `set_style` puts in from
code has no source, so nothing derives it again - its paints are what the code handed in, and a
paint from `sprite_paint` follows the scale it is drawn at by itself, holding its sheet's density.

**A look in the theme's colors**: `token, <name>[, <opacity>]` names a color of the
base `theme` record by the key a theme file writes it under - `background_recessed`, `border`, `accent`,
`text_muted` - its alpha multiplied by the opacity, from 0 to 1. It is valid wherever a color paint is:
`fill`, `border` and `text`. The paint stays **bound to the name**, as a sprite fill stays bound to its
sheet. Whenever the theme changes - `set_theme` in either form, and `theme_load` into a context, which
lands through it - every bound paint in the table is worked out again from the new tokens, at the call
and on the calling thread, as `set_style` writes. So a look written in tokens follows every preset, where
one in hex keeps its colors under all of them; both are looks. `theme_style` returns the color, so
nothing that reads a style changes. A name that is no color of the base record - an unknown word, a
number key such as `control_height`, a key of another group such as `syntax`'s `keyword` - and an opacity
outside 0 to 1 are errors naming the line, the record skipped whole. A `set_style` from code says concrete
values, so the name's bindings go with it. `examples/node_graph/assets/substance.pdoc` is a look written in
tokens.

`styles_save(context, path)` writes the table back. A paint bound to a token is written as the token,
never as the color it stands at under the theme it was saved in. A sprite fill is written as its source and the
words its record said, and nothing else: `fill_scale`, `fill_density` and `fill_texel` are written
only when a record said them, and a sprite's own fits never become lines nobody wrote. An `image` fill is written
by the name its record gave, with its region and slices. A paint set from code carries no name: it is
written as an `image` record when its texture or surface is one `register_image` (or
`register_sheet`) knows, and refused with a message when it is neither; its `fill_scale` where it
says a pixel scale, its `fill_texel` where it says a pattern's texel - a texel has no default a
registration could give it, 0 being no pattern - and its `fill_density` only where its density is
another than its registration's, so a sprite paint from code is written with none of the three and
reads back with its sheet's density.

`examples/game_ui/assets/adventure_theme.pdoc` is a whole skin as a file - every name in the game
family's table - and `design_system --item "Game controls" --sheet <sheet> --theme <that file>`
draws it.

`theme_save(theme, path)` writes every token; `theme_load(path, &theme)` overrides the
keys present and keeps the caller's values for the rest - load over `theme_tokens(...)`
or over `theme(panel)` for partial theme files. A file is validated against a built-in
schema before any token is taken from it, so a typo fails with a real message
(`theme.pdoc:2: theme: unknown key 'acent' (did you mean 'accent'?)`), never with a
half-applied theme. Pair `theme_load` with a `filesystem` watcher for live tweaking -
the `design_system` example wires the whole loop ("Save theme.pdoc", edit, watch, reload).

## Sprite sheets (`.pdoc`)

A game's atlas is the artist's: the regions, the names and the nine-slice insets are data that
change with the art and never with the code. So a sheet is a struct an app fills in code, and a
document is the *serialisation* of that struct - nothing more. A game that ships no sheet file
loses nothing.

```
sheet adventure
- image: "spritesheet-default.png"   # relative to this document; the app loads it
- size: 592, 600                     # pixels, checked against the image
- pixel_scale: 1                     # source pixels per point the art was drawn at

sprite button_brown
- region: 144, 576, 48, 24           # x, y, width, height in source pixels
- slices: 5, 5, 5, 5                 # left, top, right, bottom; absent = not sliced
- edges: stretch                     # stretch | tile; absent = stretch
- center: stretch
```

```cpp
ui::sheet_t sheet = {};
ui::sheet_load("assets/adventure.pdoc", &sheet, allocator);
image_t art = {};
image_load(&art, allocator, sheet.image_path);   // where the document's `image` resolved to
shapes::surface_t surface = {.width = art.width, .height = art.height, .pixels = art.pixels};
ui::register_sheet(panel, "adventure", &sheet, &surface);   // and once more with a texture, for the gpu backend
...
ui::box(frame, {.width = ui::fixed(160.0f), .height = ui::fixed(40.0f),
                .style = {.fill = ui::sprite_paint(panel, "adventure/button_brown")}});
```

`sheet_add` / `sheet_find` / `sheet_free` are the code-first half: the sprites are kept sorted by
name, so a lookup is a binary search and a duplicate is refused by the same walk. `sheet_save`
writes the struct back, so a tool can edit one. A sheet carries two strings about its image, and
they are two different things: `image` is **what the document says** and is what `sheet_save`
writes back, so the round trip is exact; `image_path` is where that resolved to against the
document's own folder, which is what actually opens.

What is refused, and refused where the sheet is *built* rather than at the draw - a region outside
the image samples whatever is beside it, and an inset past its own region makes a corner out of the
sprite next door: a duplicate name, an empty region, a region outside the image, insets that do not
fit their region. Each names the document and the line.

**The pixel scale is a whole number, rounded down, and the emission's.** `sprite_paint` says the
sheet's density (`paint_t::density`, its `pixel_scale`, 0 read as 1) and the emission draws the
sprite at `maximum(1, floorf(scale / density))` for the scale it draws at - the only right answer for
a `-double` sheet, whose art is already two source pixels to the point, and the same paint's answer
in every zoom and at every scale. A sprite sheet is pixel art: a corner drawn at a fractional number of
device pixels per source texel is resampled, and resampled pixel art is blurred pixel art. Down
rather than to-nearest, because a corner *larger* than proportionate is what runs a small control
into the emission's shrink path, where the corner is scaled again and drops texels - a 16-point
toggle at display scale 1.5 with a 4-texel inset spends 16 of its 24 device pixels on corners when
the scale is rounded up and 8 when it is rounded down.

A name that is not registered, or a sprite that is not in the sheet, answers `paint_t{}` and sets
**no error**: that is the same "a theme without a skin for this falls through to the tokens" answer
`theme_style` gives, and a control asks it every frame.

### `pyco-sheetc`

```
pyco-sheetc --import grid <tilemap.png> --tile W[xH] [--spacing N] [--margin N] [--prefix <name>]` (a packed grid with no manifest: every cell numbered `<prefix>_<index>` for a person to rename) or `--import kenney <spritesheet.xml> --out <sheet.pdoc> [--name <name>] [--image <path>] [--pixel-scale N]
pyco-sheetc --check <sheet.pdoc>...
pyco-sheetc --sheet <out.png> [--size N] [--columns N] <sheet.pdoc>
```

The import runs **once**: TexturePacker names regions and nothing else, and the insets are ours, so
the document it writes is from then on the source of truth. `--check` says an edit is sound and
`--sheet` draws every sprite with its slice lines over it, which is the only thing that catches an
inset that parses and looks wrong - the same pair `pyco-svgc` has, for the same reason.

There is deliberately no packer. A spike measured bleed from an atlas neighbour as zero in
all 96 of its runs, on both backends and at every scale, so padding and extrusion buy nothing that
is broken; combining several packs into one atlas is left for later.

## Game controls (`ui::game`)

A second, small component family - `namespace pyco::ui::game`, `pyco_base/src/ui/components/game/`
- written on the **public** core exactly the way an app would write it. It is not the tool family
with a skin threaded through it, and that is the point: a game button's label moves down when it
is pressed, a game list is driven by a cursor rather than by a pointer, and a game's focus is
always visible. Those are different components, not a different paint. It is also the check that
an app *can* write the same control on the public API alone -
and it is the stronger form of that check, because it looks nothing like the library's own.

> **A look is a paint, a control is a component, and the two meet in a name.** A game control asks
> `theme_style(context, "game.button", state)` and draws what it is handed. A theme with no skin
> for that name hands back nothing and the control falls through to a **flat default** built from
> the tool tokens, so the family works unskinned, headlessly and in the `nographics` build.

```cpp
game::begin_panel(frame, {.width = ui::fixed(320.0f)});
game::label(frame, "Pause", {.style = "game.text.title"});
if (game::button(frame, "Continue").clicked) { resume(); }
game::toggle(frame, "Sound", &settings.sound);
game::slider(frame, "##volume", &settings.volume, 0.0f, 100.0f);
game::list_t list = game::begin_list(frame, {.wrap = true, .cancel = true});
for (uint32_t index = 0; index < count; index++) { game::row(frame, &list, names[index]); }
game::list_event_t menu = game::end_list(frame, &list);   // which row the cursor is on, and which was taken
game::end_panel(frame);
```

### The names

Fixed, and the whole contract between a skin and the family. A name the theme says nothing about
falls through to the flat default for that slot; a state a skin says nothing about is the base
merged, because `theme_style` merges a state's overrides over `normal` and `merge_paint` goes one
level down between two image paints - so a variant says only what changed (a region, or a tint).

| name | what it paints | states that matter |
|---|---|---|
| `game.panel` | a sliced frame | normal |
| `game.panel.inset` | a recessed area inside one: a list's well, and what a caller asks for by name | normal |
| `game.button` / `game.button.primary` | a button's face | all five |
| `game.toggle` / `game.toggle.checked` | a check's box, off and on | all five |
| `game.slider.track` / `game.slider.fill` / `game.slider.handle` | the trough, the filled part, the grabbable | handle: all five |
| `game.progress.track` / `game.progress.fill` / `game.progress.ghost` | a bar, its fill, the delayed ghost behind a drop | normal |
| `game.list.row` / `game.list.cursor` | a row's face, and the cursor mark beside the focused one | row: all five |
| `game.tab` / `game.tab.selected` | a tab's face | all five |
| `game.slot` | a slot's face: `hovered` is also "a carried thing it would take is over it", `active` also "its thing is in the hand" | all five |
| `game.slot.count` | the plate a slot's count stands on, in its far lower corner - and the hand's count's | normal |
| `game.hand` | a plate behind what is carried; unset, the picture alone | normal |
| `game.banner` | a title plate over the panel it heads | normal |
| `game.tooltip` | the sheet | normal |
| `game.dialog` / `game.dialog.dimmer` | a modal's sheet and the wash over it | normal |
| `game.text` / `game.text.title` | the label paint, face and size the family's text uses | normal |

A `style_t`'s inherited fields carry the text look, so a skin says "this font, this color" **once**
on a container - `game.panel`, `game.dialog`, `game.tooltip` - and every label inside inherits it
through the scope. `game.text` is therefore left **unset** by most skins, and unset means *inherit*:
a flat default naming the theme's text color there would override exactly the sheet a dialog is
painted in. **A face says a text color only for words drawn on it**: a button's label is on its
plate and takes the color that reads there, while a toggle's label stands *beside* its square, on
whatever the toggle stands on, and is the theme's `text` checked or not - never the color for
words on the accent, which is white beside a blue square on a light preset. `game.dialog.dimmer`
is unset too by default, because the core already dims a modal with `theme_t::shadow` - a skin that
names it is adding a wash to that, and a game that wants only its own ships a theme whose `shadow`
is transparent.

### A banner, and the room it wants

`game::banner` is a title plate that **overhangs the panel it heads** - the shape the art is drawn
for. It is the panel's first child and absolute, so nothing in the panel is laid out as though it
were there, and **nothing makes room for it either**: it rises by its own height from the panel's
content origin, fills the panel's top padding and stands out past the panel's top edge by its
height less that padding, over whatever is above the panel. Only the caller knows the padding and
only the family knows the height, so the family says it:

```cpp
const float32_t padding = 12.0f; // the panel's, stated by the caller
// how far the plate stands above the panel's own edge, left above the panel
float32_t room = maximum(0.0f, ui::game::banner_height(frame) - padding);
ui::begin_box(frame, {.width = ui::grow(), .padding = {.top = ui::points(room)}});
ui::game::begin_panel(frame, {.id = "pause", .padding = ui::edges(padding)});
ui::game::banner(frame, "Paused");
```

`banner_height(builder, options)` is the one definition the plate itself is sized by - one and a
half of the family's control heights, or its heading and that heading's room where they are taller,
or `banner_options_t::height` where the caller said one - so what it answers is what the solve
makes the plate, at any scale. A panel whose top padding is as tall as the banner needs no room at
all: the plate stands inside it. (The gallery's own entry left none, and its banner lay over the
paragraph above it until somebody looked.)

### Three rules every signature follows

Everything here is shaped by what `examples/node_ui` has to be able to say from
data - anything it cannot say from data is a defect in this family:

- **every options struct holds plain values and no callback**, checked as a `static_assert` of
  trivial copyability in `pyco-base-tests`, so a control's options are a record an editor can
  hold, copy and serialise;
- **every control takes an `id` the caller may set**, the label being the default, as everywhere;
- **every value is the caller's** - a pointer, in and out - and every control returns an `event_t`
  (`pressed, released, clicked, changed, chosen, cancelled, focus_gained, focus_lost`) rather than
  a bool, so a state machine reads the record and updates its own variables. The list keeps no
  selection and the tabs keep no index.

`clicked` is the control being **activated**: a click, Enter or Space, or south on a pad - the core
routes all three the same way, and in a family built for the pad that is what "clicked" has to mean.

### Focus is always visible

The tool family's ring shows only for a keyboard user, which is right for a tool and unusable for a
game: a pause menu whose cursor vanished the moment somebody clicked a row could not be driven from
a pad at all. So a game control derives its state itself - a forced state, then disabled, held,
hovered, then `item_t::focused` **alone** - rather than reading the core's resolved `item_t::state`,
which answers `focused` only under `show_focus`. Every control here also asks for
`item_options_t::no_focus_ring`: the skin's focused face is the cursor, and the theme's ring drawn
on top of it would fence every control in.

### The lip

A game button's content moves down while it is held and its face does not. That is **two paddings
on the content box summing to a constant** - `top = lip * weight[active]`,
`bottom = lip * (1 - weight[active])` - and not an offset: `box_t::motion` means "ease into the
place the solve gives you" and cannot carry one. The button's own box therefore keeps its size in
every state and the hit box cannot move with the label. Measured at three scales and
kept as a picture in `game_scale_page`: two points of travel at every scale, the face the
same size held and at rest.

### A paint's rotation, and why the bars needed one

`paint_t::rotation` turns an image **source** clockwise in quarter turns before it is sampled. It
is not a transform on the box: the drawn rectangle keeps its axes, the nine-slice's cells are
mapped through the turn as well, and the drawing stays on the pixel grid. The style file says it as
`fill_rotate: 90 | 180 | 270`; a sheet document carries no rotation at all, because **rotation is a
property of the use** - a vertical health bar is the same sprite unrotated.

It exists because of one rule: **a nine-slice can only stretch an edge that is uniform along the
stretched axis.** Kenney's progress art is a vertical capsule - straight sides, an arc at each end -
so drawn sideways its top and bottom edge cells *are* the arc, and stretching them across the width
smears it into a lens whatever the insets are cut at. Turned a quarter, the arcs are the drawn
**ends** at their own size and what stretches is the capsule's straight side, which is uniform.
Every bar skin in the tree sets a quarter turn for that reason.

Under a quarter turn the drawn corner sizes are the source insets permuted - the drawn left and
right are the source's top and bottom - and the drawn cell at (row, column) reads the source cell at
(2 - column, row). `test_ui_paint_rotation` checks both halves: the sampler texel for texel through
the identity-coded probe atlas, and the cells as arithmetic over the emitted records.

### The pad

Nothing here learns a pad exists. `description_t::gamepad_navigation` makes south Enter, east
Escape and the d-pad and left stick the four arrows, all through the core's own key path - so a
list row is an ordinary tab stop that spatial navigation walks, a focused slider steps on left and
right with the core's repeat, and a dialog's east arrives as the Escape the sheet already declared.

Two rules are the family's own. **A list must not trap the pad**: its rows are tab stops and
nothing more, so Down on the last row reaches the Back button under the list -
`list_options_t::trap_focus` is for the list that owns the whole screen, and it is off by default.
And **cancel is off by default** (`list_options_t::cancel`): east and Escape are the core's path to
the innermost layer, and a chord declared is a chord taken, so a list inside a dialog must leave
them alone or the dialog can never be dismissed from a pad.

Wrap-around is two chords rather than a navigation of its own: the first row declares Up and the
last declares Down, and every row between them is the core's. It is a **focus request**, so it
lands at `end` like every other one - the row reports the chord in the frame it arrives and the
cursor is on the other end in the frame after.

### Slots and the hand

A **slot** is a face, the picture of what is in it and how many - and **one item that is both ends
of a carry**. What is in it is picked up from it and what is carried is put down on it, and
everything a carry is, the core does ("Held, or carried" under Drag and drop): the slot adds a
look and the words it reports, and keeps nothing.

```cpp
struct place_t { uint32_t grid, index; };                       // where a thing lies: the game's own record
static const char *const TAKES[1] = {"application/x-my-game-place"};

place_t here = {SATCHEL, index};
game::slot_options_t options = {};
options.width = options.height = ui::fixed(56.0f);
if (bag[index].count)
{
    options.sprite = bag[index].sprite;                         // what is in it
    options.detail = bag[index].count > 1 ? count_text : nullptr; // ... and how many
    options.format = TAKES[0];                                  // what is carried from it: the game's bytes,
    options.data = &here;                                       // copied as the slot is declared
    options.size = sizeof(here);
}
options.takes = TAKES;                                          // what may be put down on it
options.take_count = 1;
game::slot_event_t slot = game::slot(frame, "##bag", options);
if (slot.dropped)   { move(slot.drop.data, here); }             // the taker carries the move out
if (slot.refused)   { buzz(); }                                 // put down where nothing takes it: still carried
if (slot.secondary) { send_one_across(index); }                 // the right button, or the pad's north
...
game::hand(frame);                                              // once, after the screen
```

- **Picked up three ways, put back one way.** A press that travels is a held drag, as on any
  source. An activation - a click, Enter, Space, the pad's south - picks the thing up with nothing
  held (`drag_pick_up`) where there is something to carry, and is `event.clicked` where there is
  not; under `click_selects` the pointer's click is always `clicked` and only a key or the pad
  picks up. However it was picked up, let go or put down **on the slot it came from** it is where
  it was (`drag_source_t::put_back`): pressed twice, or dragged a few points and let go, nothing
  has moved, whatever the game declared behind its slots.
- **The four words of a carry are the frame's word about the drag it shows** - `picked_up`,
  `carried`, `put_back`, `taken`, read off `drag_payload` (`began`, in flight, `ended` and its
  operation) and never off the item's gesture. So of a slot declared in the frames that show its
  drag every `put_back` and every `taken` follows a `picked_up`: a whole carry inside one frame's
  events is `picked_up` and `put_back` together; a drag begun in the events another ended in is
  `picked_up` a frame later, where it is first shown, and one let go before that frame is nothing
  to the slot at all; a slot away for the frame that shows the beginning is not told `picked_up`,
  as one away at the end is not told the end.
- **A slot with no `format` carries nothing** - which is what an empty slot says - and one with no
  `takes` takes nothing. Both operation masks read 0 as a **move**: in an inventory a thing is moved.
- **A slot decides by content where the game does**: the game reads the drag (`drag_data`) as it
  declares and hands `takes` only when what is carried fits - a helmet slot under a sword hands
  none, declares no target, and is dark. A frame behind, like every decision made by content.
- **No sixth state.** A slot a carried thing it takes is over wears `hovered`, under the pointer
  and under the cursor alike; the slot a drag in flight came from wears `active`, with its picture
  at `GAME_CARRIED_ALPHA` (0.35); the cursor is `focused`; a disabled slot's picture is as faint as its
  face. What refuses a drag shows nothing of it. Asked of the core every frame, remembered by
  nobody - a forced state and `disabled` stand over all of it.
- **The count stands on a plate of its own** (`game.slot.count`: flat, the slot's resting ground,
  opaque), so it reads whatever the picture under it is. Over the picture itself a count reads only
  where the picture happens to be dark.
- **The picture is drawn in the slot's own square** - the smaller of its two sides, fitted with its
  aspect kept, an element the solver places on whole pixels. A slot sized in points draws it at
  that size in the frame it is declared; one whose size the solve decides (`grow`) draws it **a
  frame behind its own size**, and at the family's control height in the one frame it first appears.
- **The left button is the slot's and the right is `secondary`'s**: a slot's drag is its left
  button's alone (`item_options_t::drag_buttons`), so the right button - and the pad's north - is
  the game's second verb however far it wanders, with something carried or without.

**The hand** draws what is carried, where it is: `game::hand(frame)` once a frame, after the
screen. It draws **from the drag and not from the slot** - a slot's drag carries, beside the game's
own bytes, a flavour of the family's saying what the slot showed - so it draws while that slot is
scrolled away or its screen has changed tab, and one function draws a slot's picture and count and
the hand's. At the pointer it stands right of and below it by `DRAG_IMAGE_OFFSET`, mirrored where
the window ends; on the cursor it is anchored to the cursor's element and lifted off it, over its
upper far corner - `{above, end, -overlap}`, a negative gap being overlap - so the slot's face
stays readable under it. It is brighter over what would take the thing than over what would not
(`GAME_HAND_IDLE_ALPHA`: 0.6 of its opacity), and it declares nothing for a drag that is no slot's: a tool's chip
carried across a game's screen keeps the core's image.

**A screen that is left while something is carried puts it back**, and only the game can say so:
a carried thing outlives the slot it came from, which is what lets it cross a tab. Call
`ui::drag_cancel(frame)` on the frame the screen changes.

**Tabs spring.** A `game::tabs` tab that is not the selected one comes forward when a payload is
held over it, or carried onto it by the cursor, for `DRAG_SPRING_DELAY` - `*selected` written,
`changed` and `chosen` said, and no `clicked` - which is how a thing reaches a slot on another page
of a bag. Any payload, as a dock's tab: the tab cannot know what the page behind it takes.

`examples/game_ui`'s crafting screen (key `0`) is this written out whole: a satchel and a bench of
slots, one function that moves a thing, called from a slot's `dropped` and from nowhere else, a
bench that takes ingredients only, and the line under the satchel reading the drag.

### Where to look at it

`design_system --item "Game controls"` draws the whole family from the flat defaults, so every
preset in the theme picker changes it; `--sheet <path>` hands it a sprite sheet document and the
same entry comes out in the artist's art with not a line changed. Its row of slots is to carry
between by hand. The golden pages are `game_page`
(the same screen twice, skinned and flat, every control in its five states, a list holding its
cursor and a bar mid-pulse), `game_layers_page` (the dialog and the tooltip, which a states page
cannot hold because a modal dims the window it is over), `game_scale_page` at 1, 1.5 and 2, and
`game_drag_page` and `game_carry_page` at 1 and 2 (a slot's five faces skinned and flat, and a
thing really carried: dragged with the button held in the skinned half, and picked up and walked
by the keyboard in the flat one - two pages because one pointer carries one drag).

### Declaring the family from data

`examples/node_ui` is the check that the three rules above are true rather than merely stated: a
Godot-flavoured tree of plain nodes, one walker that turns a node into a control, and a three-state
machine whose transitions read the events the walker wrote down. The frame is
`_declare_node(frame, &walk, machine.root[state])` and nothing else - no show, no hide, no sync.

A node holds the **library's own options struct, verbatim** - that is the strongest form the "plain
values, no callback" rule can take - plus the three things a control takes as *arguments* rather
than options, because they are the control's identity or its value's domain: the label, a slider's
range, and a sprite's size. Values live in the game's own struct and a node points at one by index,
so the same subtree can be declared against a different save file without a node changing. The id
the walker gives each control is the node's **path**, which is what makes an element traceable back
to a tree row in the inspector.

A **slot** is a node kind like any other: what is carried from it is a format
and bytes and what it takes is a list of formats, all plain values in the options struct; what it
*holds* is the game's, pointed at by index, and a put-down is the game changing two of its values
on the slot's `dropped`, read off the event slot as every transition is.

Nothing in it needed a change to the family. The one thing the tree deliberately cannot say is
"east pauses the game": while a HUD is up nothing has the keyboard, so there is no control for the
chord to route to, and a pause button belongs to the game loop rather than to a component - the
example reads it with `application::key_pressed` and `application::gamepad_button_pressed`, gated
on `ui::wants_keyboard` and asked **after** the frame, since that answer describes the resolve that
has already run.

```
node_ui --state title|playing|paused      the screen to open on
node_ui --flat                            the family's flat defaults instead of the adventure skin
node_ui --selftest                        the machine driven headlessly; exit 0 on pass
```


## The game_ui example

`examples/game_ui` is the family in a game: ten pages on the number keys (and `--page N`, 0 being
the tenth), the HUD drawn over a scene that moves, and **two skins arriving through two different
doors**.

Pages 2, 3 and 4 are one function - the pause menu - drawn after a different skin ran, which is the
whole claim of the game family: a look is a paint, a control is a component, and swapping the first
changes not a line of the second. Page 2's skin comes **from files** (`assets/adventure.pdoc` for
the sheet, `assets/adventure_theme.pdoc` through `styles_load`), page 3's is built **in code**
(`set_style` per name over four 48 x 48 tiles, each one `sheet_t` with one sliced sprite covering
it - the fantasy-borders pack ships loose PNGs and no atlas, which is what `sheet_init` +
`sheet_add` are for), and page 4 is `set_style(name, {})` per name, which is the one direction a
theme file cannot say.

With the graphics module the HUD is drawn over a field of spinning cubes on a window with a depth
buffer and 4x MSAA - the interface in the game's own frame, which is `ui::render(panel, commands)`
after `graphics::end_pass` and against the backbuffer the window resolves to. It is not drawn
*inside* the scene's pass and cannot be: the ui's pipeline has no depth target and one sample.
Without graphics (`--software`, and the `nographics` preset) the same nine pages are drawn over a
flat ground through the software rasteriser.

```
game_ui --page 1..9            the page to open on
game_ui --health 0.2           a bar under the pulse threshold, so the pulse is in the picture
game_ui --time <seconds>       the *game's* own clock pinned there, with the family's motion settled
game_ui --open quit            the dialog staged over the settings page
game_ui --carry                the crafting screen with its first thing picked up by a real key
game_ui --theme <file.pdoc>     a designer's own skin over whatever the page set
game_ui --pad-selftest         the menus driven headlessly; exit 0 on pass
```

**The crafting screen** (key `0`) is an inventory and a bench of `game::slot`s, and nothing in it
knows what "carried" is: a thing is dragged between slots with the button held, or picked up by a
click, Enter or the pad's south and put down the same way, and `game::hand` - declared once, after
the page, for every page - draws it. What a slot carries is *where the thing lies* (which grid,
which place), never what it is; **one function moves a thing**, called from a slot's `dropped`
alone - placed, changing places, or added to the pile of its kind, by what the two ends hold; the
bench takes ingredients only, decided by content, so a made thing carried over it finds it dark
and is refused; the right button or the pad's north sends one of a pile across; and the satchel
keeps one pile a kind, so there is always room for what the bench hands back. Leaving the screen
while something is carried calls `drag_cancel`.

`--pad-selftest` drives two halves two ways, and the split is the library's rule rather than a
shortcut: the context that takes a pad is the one whose window has the **keyboard focus**, and a
hidden window never has it - so the menus are walked with the keys south and east map to, and a
**virtual pad** checks the half before that, from SDL through `application` to
`gamepad_button_pressed`. A headless pad check needs `SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS`,
which a game must never set. It then works the crafting screen: Enter picks a thing up and four
rights walk it across the satchel into the bench, where Enter puts it down; and with a **real
pointer** at the hidden window, one event a frame - a click picks the torch up, the bench refuses
it and it is still carried, Escape puts it back; a thing is dragged onto the bench with the button
held, clicked up and clicked down, dragged a few points and let go on its own slot, pressed twice;
the right button sends one of a pile across; and the screen is left with a thing in the hand, and
nothing is carried after.


## App tokens: extending the theme

A tool with components pyco base knows nothing about - a code editor, a node graph - declares
its own tokens as a plain struct plus a field table, which is exactly how pyco base describes
its own tokens internally. `theme_load` / `theme_save` then round-trip both sets, and
validation covers both:

```cpp
struct graph_theme_t { color_t node, edge; float32_t port_radius; };
static graph_theme_t graph_theme;

static const ui::theme_field_t GRAPH_FIELDS[] = {
    ui::theme_color_field ("graph", "node",         offsetof(graph_theme_t, node)),
    ui::theme_color_field ("graph", "edge",         offsetof(graph_theme_t, edge)),
    ui::theme_number_field("graph", "port_radius",  offsetof(graph_theme_t, port_radius)),
};

ui::set_theme_fields(panel, &graph_theme, sizeof(graph_theme),
                     GRAPH_FIELDS, PYCO_COUNT_OF(GRAPH_FIELDS),
                     reset_graph_theme, &graph_theme);
```

The struct belongs to the app - pyco base never allocates it and reaches it through the
offsets - so reads stay plain typed field access (`graph_theme.node`) with no lookup,
which is what a component drawing a token per character needs.

A field's **group** is the record's name, so a theme file sections the way a settings file
does, and a typo is caught inside the group:

```
theme
- accent: 0.85, 0.45, 0.1, 1

theme graph
- node: 1, 0.2, 0.2, 1
```

`theme.pdoc:4: theme graph: unknown key 'nod' (did you mean 'node'?)`

Three rules follow from pyco base having groups of its own (`syntax` and `editor`):

- A group is a **section of the file**, not a table's private space. A group both pyco base and the
  app declare is written as one record carrying both sets of keys, and read back into both.
- An app's field may not **shadow** one of pyco base's in the same group - `set_theme_fields`
  refuses the table and says which key - because one key read into two places is a value that
  cannot round-trip.
- A record naming a group **nobody** declares fails the load, with the record and the nearest
  group there is (`theme.pdoc:3: theme: unknown group 'sytnax' (did you mean 'syntax'?)`), rather
  than being silently ignored. The known set is pyco base's groups plus whatever
  `set_theme_fields` has registered *at the moment of the load*, so **an app registers its fields
  before it loads a theme** - otherwise its own groups are the ones reported unknown, and a file
  the app itself wrote will not load back. Register at start-up, beside the context, and load
  after.

Use the **context overloads** - `theme_load(panel, path)` and `theme_save(panel, path)` - to
carry the app's fields; the context-free `theme_load(path, &theme)` is pyco base's tokens only.
Keys present override, missing ones keep whatever the app already had.

### The reset callback

pyco base cannot know what `syntax.keyword` should be in each preset, so the app says:

```cpp
static void reset_editor_theme(void *user_data, ui::theme_preset_t preset) { ... }
```

It fires once from `set_theme_fields` for the context's current preset - so the preset
`create()` applied is covered without the app doing anything - and again on every
`set_theme(panel, preset)`. It deliberately does **not** fire on `theme_load` (the file
carries the app's own values, and resetting would clobber what was just read) nor on
`set_theme(panel, theme_t)`, which is the built-in block only.

On the **core** the whole theme surface is the same three calls, with one difference that
follows from a theme being deferred there: `set_theme` takes effect at the next `begin`, so
the callback fires at that begin rather than at the call - the app's tokens and pyco base's
change together, which is what a component reading both requires. A `set_theme(context,
theme_t)` cancels a reset a preset asked for and no begin has fired yet, which is what keeps
a `theme_load` (it lands through exactly that call) from being overwritten by the preset it
replaced.

The library persists no layout of its own, and never writes a settings file behind the app's
back. What a tool wants kept between runs it keeps itself, through `filesystem` and `document`:
a theme is a `.pdoc` file, and so is a dock layout (`dock_layout` / `set_dock_layout`).

## The design_system example

`examples/design_system` is the living reference, and it is built from the components it
demonstrates: a navigation column of entries on the left and the picked entry's page on the
right, with every state forced through `push_forced_state` so one PNG shows all five. Its flags
are `--item <label>` (the entry, by name subsequence), `--theme`, `--software`, `--screenshot
out.png [--frames N]`, `--width`, `--inspect` (the inspector over the gallery), `--open <layer>`
(one floating layer staged open, which is the only way a headless run pictures one), `--tabs` and
`--tab-shape angled`. Every control it draws also has a case on one of the golden pages of
`pyco-ui-tests`, compared on both backends.

### Frame statistics

`ui::statistics(context)` hands back what the frame just past cost: `input`, `declaration`,
`inspector`, `measure`, `layout`, `emit`, `upload` and `draw` in microseconds - disjoint, so their
sum is the frame - plus the element, primitive and text-leaf counts. They are measured whether or
not the inspector is shown (its Timing pane draws exactly these), so a tool puts a frame budget on
screen with them. Read it **after `render` / `present`**: `upload` and `draw` happen after `end`
and are charged to the frame they belong to.

Three more are counts of what the gpu backend's `upload` asked of the gpu, 0 on the
software backend: `shaded_pixels`, the pixels the frame's uploaded records' quads cover inside the
frame under a draw into a single-sample target with the default projection - a pixel under three
records counts three; `clipped_pixels`, those of them whose records walk their clip chain at every
pixel; and `culled`, the records not uploaded because nothing of them can show. They stand in for
the gpu's time, which SDL_GPU does not give: the gpu's work is mostly its fragments. The two pixel
counts are worked out when `statistics` is called, from the frame the context last uploaded, and
kept for that frame - an application that never asks pays nothing for them - and are 0 for a
frame not uploaded.

`design_system --benchmark --item <label>` is what they are for here. It draws one entry headless
for N frames and prints a **median, p90, p99 and worst** - never a mean, because a frame budget is
about the worst frames - of the wall clock around the engine's own calls, then the phase record
under it, then the counts; `--track-memory` adds the peak through a tracking allocator. Run it on
the `release` preset, one process at a time and with a pause between runs: two of them started
back to back share a GPU teardown and the tail triples.

The caveats are printed with the numbers, because a number without them is worse than none: only
the CPU is measured, a signed-distance quad is not a triangle so a primitive count is not
comparable with another engine's, and one entry is not a gallery. What this engine and Dear ImGui
each cost on the same page - the last thing measured before that engine was deleted, and what the
port cost - was measured when the port was made.

## The workbook example

`examples/workbook` is the other half of the answer: design_system shows every control on its own,
and this shows what they are *for*. It is a tool application in the shape an editor or a modelling
tool has, and every part of that shape is a component:

- a **custom titlebar** over the sidebar (`custom_titlebar` on the window, `begin_titlebar`
  indenting past the system buttons, and `application::set_hit_test` answered from
  `core::titlebar_drag_at`), with the window's own buttons in the trailing group where the OS
  draws none;
- an **actionbar rail** whose selection says which sidebar is shown - the workbook catalog, or the
  selected sheet's settings in a **property grid** at the rail's foot. The catalog carries a
  **compact toolbar** of its own (new sheet, expand and collapse all, and a trailing toggle that
  lists only the open sheets) over a search field that is always on the pane rather than a mode to
  switch into, which is what a sidebar looks like everywhere;
- a **split pane** between the sidebar and the workspace, its size the app's own float;
- a **dockspace** filling the window from the very top, its tab bar at titlebar height and flagged
  `titlebar` so the space beside the tabs drags the window, with a "+" of the app's own in
  `tab_bar_trailing`. Each open sheet is a panel; drag a tab to put two sheets side by side;
- inside a panel, a **compact toolbar** (`toolbar_items`, so a narrow panel folds its commands into
  the overflow) over a **table** drawn as a spreadsheet: `gridlines`, banded rows, a row-number
  gutter, right-aligned numbers and a computed total;
- a **statusbar** with the sum, average or count over the selection and the theme picker at its
  trailing end - the same stepper the gallery uses.

The model is the app's own plain data throughout: the sheets are arrays, the display order is the
app's answer to `sorted`, row ids are the sheet's and never move, and which documents are open is
the app's question rather than the dock's - `begin_panel` docks whatever it is handed. Its flags are
`--sheet <name>` (by name subsequence), `--split <name>` (a second sheet staged beside it, since a
headless run cannot drag a tab), `--zoom <factor>` (the sheets opened at a zoom, since a headless run
has no Control+wheel and no trackpad - and a picture is the only check for a band whose contents have
outgrown it), `--rail workbooks|sheet`, `--theme`, `--software`,
`--screenshot out.png [--frames N]`, `--width` / `--height` and `--inspect`.

## The imaging example

`examples/imaging` is the consumer that proves the authoring family together, the way the workbook
proves the grid: a small image tool, every part of which is a component the library ships.

- a **custom titlebar**, and a **toolbar** with Open (the platform's file dialog), Fit, Actual
  pixels, a zoom stepper around the percentage, and toggles for the checkerboard, the pixel grid,
  the rulers and snapping to guides;
- the **canvas** filling the window's middle, with `CANVAS_INTERACTIVE` - and **not**
  `CANVAS_WHEEL_ZOOM`, though it owns its space: that flag would cost a trackpad nothing, since only
  a mouse's notch gets through the zoom's gate, but a mouse's bare wheel scrolls the picture in an
  image editor and the modifier is what makes it a zoom. Here the wheel and two fingers scroll the
  view on both axes, a pinch and Control or Command with the wheel zoom about the pointer, and
  Space-drag and the middle button pan;
- a **split pane** whose second region is the adjustment stack and keeps its width as the window
  resizes (`track_second`) - Levels over the source's histogram, Curves with the composite and the
  three channels (the other curves faded behind the one shown through `others`, the histogram behind
  the grid), and a Gradient map - each with an opacity, and at the top the histogram of the result;
- a **statusbar** with the zoom, the pointer in image pixels, and the probe's color as a swatch over
  the checkerboard and a hex, and the selection's size while there is one.

**The pipeline is the app's, and it runs when something changed and never per frame**: an
adjustment's `changed`, an opacity, Escape's `cancelled` (which put a drag's value back, so the
picture has to follow it), the selection moving and a new picture. Each adjustment is baked to a
256-entry table - `levels_bake` master then channel, the curves composite then channel composed in
float and rounded once, the gradient sampled at every luminance - and the tables are applied on
`parallel_for` over the rows into the working surface, which is what the canvas draws and what its
probe reads. With graphics the texture is then updated **whole**, which is the upload that cycles, so
the frame drawn after it reads the new pixels. The result is binned through `histogram_add_surface`
handed the jobs context - the histogram's own parallel door, one counting pass split by rows -
and never through a copy of the counting. A **selection limits both**: the stack applies inside it
and the source shows outside it, and both histograms are the selection's.

What an image tool answers, the example answers: a click on the canvas drops the selection (the view
never does it for the app), a double click fits, the canvas's `context_menu` opens Select all,
Deselect, Fit, Actual pixels and Clear guides at the pointer - never on a ruler, where the canvas
reports none - the guide events say where a guide went, and the gradient editor's `context_menu`
offers Reverse and Distribute on the run. What it leaves unread it leaves because nothing in it acts
on it: `committed` everywhere, since there is no undo stack; the editors' activation, which nothing
here depends on; and the canvas's `pressed` / `dragging` / `released`, which are for a tool of the
app's own and the selection is the canvas's.

Its flags are `--file <path>` (a PNG or BMP; otherwise the picture is generated from `--seed <n>`, a
sky, a field of noise and three shapes drawn through `shapes`, one of them an alpha hole),
`--plain` (the stack at identity; the default is a warm grade, so a first frame shows the stack doing
something), `--select <x,y,w,h>` and `--zoom <percent>` (a selection and a zoom staged before the
first frame, since a headless run has no pointer), `--scroll <points>` (the adjustments pane
scrolled, since it has no wheel either), `--theme`, `--software` (also in the `nographics` build),
`--width` / `--height`, `--inspect`, `--screenshot out.png [--frames N]` (the ui's motion off, so a
picture reads no clock), `--track-memory --close-after N` (exit 1 on a leak) and `--selftest`, which
drives the gestures through real SDL events pushed at its own hidden window - a wheel notch with
Command held (Control off Apple), a pinch, two fingers on a trackpad that must scroll the view on
both axes by exactly the core's travel and leave the zoom alone, a guide out of the top ruler and
back onto it, a selection - and checks a known levels and a known curve against their closed forms
inside the selection and outside it. Exit 0 on pass. A pushed key event does not move the modifier
flags SDL stamps on the wheel, as the platform's own delivery does, so the selftest sets them with
`SDL_SetModState` beside it; and its pinch names the window, since the OS names none and a hidden
window is never the one the pointer or the keyboard is in.

## The assets example

`examples/assets` is the consumer that proves drag and drop together, the way imaging
proves the authoring family: an asset browser and an inspector in one window, and every drag a
person makes between them.

- a **folder tree** on the left - folders only - whose every row takes files (`drop_target`) and
  springs open under a held drag, which is the tree's own doing;
- the folder shown as **tiles** (`tile_view`) or as a **list** (`table_view`), under a toolbar with
  the path as a breadcrumb of buttons - each one a folder, so a drag let go on one moves what is
  carried up to it - a search field, the switch between the two and the tiles' size;
  **the bar holds what is on it at every width**: the path is the solver's collapsing row
  (`box_t::collapse`), so the levels that do not fit fold away, nearest the project first, behind
  one "..." crumb whose menu goes to each of them, while home and the folder being shown never
  fold - that one's name is the last thing to be cut, and it is cut: its crumb is a *row*, since
  a `fit` leaf lying across a column keeps its own width however narrow the column is made, and
  the name then runs on under the search field with its box held in place around nothing; the
  rows of the "..." menu are named by their folders and not by their folders' names
  (`"terrain##<id>"`), since a path may say one name twice and a row's id is its label; the search
  field is the part with slack, a floor and its full width where there is room; and the pane's
  floor is what cannot fold, so neither divider and no window size puts one control over another;
- an **inspector** of a material in a property grid: Albedo and Normal map (`reference_field`s
  that hold pictures), Footstep (one that holds a sound), a name (a `text_field`, which takes text
  and so takes no file) and an export path (a `path_field`, which takes one `.pdoc` file). Its
  floor is what an inspector cannot fold - its labels as they open (104), a value at its least
  (120: a slot's picture, its name at the floor a reference field cuts it to, its clear mark) and
  the pane's edges (16) - so **the window's least width is three floors and two dividers**: the
  tree's 160, the browser's 496, the inspector's 240 and 16, which is 912. At that width a slot
  says its name cut and no folder after it, the name being the last thing to give way;
- a **statusbar** that says, while a drag is in flight, how many things are carried and what
  letting go here would do, read from `drag_payload` and from whatever reported `drag_over` - and,
  of a drag from another application (`drag_payload_t::external`), that it is one: its files, or
  its text.

**It works on real files**, in a project it generates on first run into a directory of its own
under the preferences directory (`--root <dir>` for another), and it **writes** none outside that
root: every destination is a folder of the project joined with a name that holds no separator. A
directory is generated into only when it is missing or empty and removed only when it carries the
example's own marker file. **The project is the files and folders under the root**: a symbolic
link in it is on disk and is not shown, being a door out of the root - as a folder it would be
somewhere a move writes to - so every asset's path is the root's and the names under it. Nor is
what is neither a file nor a folder: an asset is told by its name, and a pipe called `x.png` would
be a picture whose thumbnail's decode opens it and never comes back.

**Files from another application are imported by the folder they are let go on**.
A file or a folder dragged in from a file manager is read where it is and **copied** in,
never moved - another application offers a copy or a link, so a folder's "move or copy" comes to a
copy - under a name nothing there has. A folder is copied whole; a symbolic link inside it is left
out and said ("2 left out"), a folder being what is in it and not what a link in it points at.
A **slot** takes a file only where it is one of the project's own - a picture dragged back in from
the file manager - since `resolve` is a lookup, asked as the field declares on every frame a drag
it could take is in flight, and may neither write a file nor ask the disk: a file from anywhere
else is nothing to a slot, and is imported by letting it go on a folder. **What the dragged file
is to the project is a fact of the drag**, so the app works it out once - one canonical path, in
the first frame that sees the drag (`drag_payload_t::began`) - and its three slots look that
answer up by the asset's id, at the hover and again at the drop. Asked by each slot it would be
the disk three times a frame, and of a path that cannot be asked - a symbolic link to itself -
three lines of log a frame for as long as it is held; and every drag is asked afresh, the answer
being one drag's and saying nothing of the next one's file. The export path takes a file as a
path, and the name takes text.

Two things keep that copy honest, and each covers what the other cannot:

- **A path from another application is another application's spelling.** `--root /tmp/x` keeps the
  root as it was typed, and a file manager drags the same folder as `/private/tmp/x`, `/tmp` being
  a symbolic link on macOS: compared as written, the project's own folder is a stranger, and
  copying it into one of its folders is copying a directory into itself. So the root is made
  canonical once (`filesystem::canonical_path`) and each dropped path as it is taken, and one
  question is asked of the two: **is the folder it would go into the thing itself, or inside
  it?** That refuses the project's own folder, a directory the project is in, and a folder of the
  project let go on its own inside.
- **A copy is of a snapshot.** All of what is to be copied is listed before anything is written,
  going through no symbolic link (`filesystem::is_symbolic_link`, asked of every entry), so the
  list is the tree that is really there and has an end - a link to the folder it stands in is a
  tree with none to anything that follows it. A destination inside its own source is then one
  finite copy of what was there, and not a copy handed its own output for as long as a path can
  be. That is the half a comparison cannot give: a path is a spelling and not a file's identity,
  and one directory can have two that nothing sees as one (`/Users/x` and
  `/System/Volumes/Data/Users/x` on macOS, each of which the file system answers as it was asked).
  A bound that cannot be wrong beats a guard that must not be forgotten.

**One function serves all three lists.** `_provide` is a `drag_ids_provide_t`: the tree, the table
and the tile view each hand it the ids that are dragged, and it answers in two formats - the app's
own (the ids: what a folder and a slot take) and `text/uri-list` (the files: what the path field
takes). The drag allows a copy, a move and a link, and each place it is let go picks its own: a
folder moves, or copies under the copy key; a slot links. A folder and a slot name **both**
formats, the app's own first: a drag from this window carries both and is taken as its ids, which
is what moves a file and keeps the asset it is, and one from another application carries files
alone - the app's format is under `OWN_FORMAT_PREFIX` and is neither taken in nor handed out,
and inside the process it is taken only by a target that names it, a pattern with a star in it
taking no format of that namespace.

**The target carries out a move.** A folder that takes a drop writes it down - the ids copied out
of the drag's bytes, which are gone with the drag - and the next frame carries it out before
anything is declared, with `filesystem::rename` or `filesystem::copy`. The view the files came from
is told nothing and needs nothing: a tile that scrolled away mid-drag is not declared when its drag
ends. Everything a frame decides that changes what the views are drawing goes the same way - a
folder opened by a double click, a rename, a new folder.

**An asset's id is the app's and outlives its path.** A file that is moved or renamed keeps its id
- the app carried the move out, so it knows the old path and the new are one thing - which is what
keeps a slot of the material referring to a picture after that picture has been dragged to another
folder, or its whole folder has. An engine keeps the id in a meta file beside the asset; the
example keeps it for the session.

**The thumbnail cache is the app's**, because what to keep, for how long and how much of it is a
policy: two hundred and fifty-six pictures, the least recently drawn given up first, never while a
drag is in flight (its image may be showing any of them). A miss is decoded and scaled on a `jobs`
worker (`image_load`, then `image_thumbnail`) and handed to the main thread with `run_on_main`,
which alone touches the cache and makes the texture - or, without a device, keeps the pixels as the
surface the software backend draws. The key is the file's path and when it was last written, so a
picture edited on disk is decoded again and a decode that lands after its file changed is thrown
away. Only what is drawn is asked for - the tile view pulls a screenful - and at most six decodes
are in flight, so a fast scroll past five hundred pictures decodes what it stops on.

What it found in the library is `tile_view_id`: a folder just opened is shown from its top
(`set_scroll_offset` on the view's own element), and the selftest has to know where a tile is.

**Look at two pictures after touching its bar**: `--width 900` (the window comes up at its floor,
which is wider) and a folder six levels deep at that width whose own name is longer than the bar
has room for. The selftest checks the bar's rectangles - disjoint, inside the bar, and the shown
folder's name inside its own crumb - and a rectangle cannot see ink: a label drawn outside its own
box is a picture's to catch.

Its flags are `--root <dir>`, `--folder <path>` (the folder shown first, from the root),
`--select <name>` (a file of it selected), `--list`, `--tile-size <points>`, `--open picker` (the
albedo slot's picker staged open, since a headless run cannot press its door), `--theme`,
`--software` (also in the `nographics` build), `--width` / `--height`, `--inspect`,
`--screenshot out.png [--frames N]` (the ui's motion off and the thumbnails decoded where they are
asked for, so a picture depends neither on the clock nor on how far the workers had got),
`--track-memory --close-after N` (exit 1 on a leak) and `--selftest`.

**The selftest** drives every drag through real SDL events pushed at its own hidden window, one
event a frame as a hand makes them, on a project of its own that is made afresh every run. It aims
through what the last frame said of itself and nothing else - `element_result` of `tile_view_id`
and of a field's own label, and the rectangle a tree and a table hand their row callbacks - and
reads every outcome off the disk and the app's model: a picture dragged onto Albedo sets it, as a
link; a sound dragged onto Albedo is refused and changes nothing, and the sound's own slot takes
it; a picture dragged onto a folder of the tree moves the file on disk, and the slot that referred
to it still does; with the copy key held (Option on a Mac, Control elsewhere - the key event and
`SDL_SetModState` beside it) it is copied; Escape mid-drag ends the drag with the button still down
and moves nothing; a drag held over a shut folder opens it; a drag pushed against the bottom of the
folder of five hundred scrolls it until the tile it began on has left the window, the drag still in
flight, and is then dropped on the folder's tile at the very end, which moves the file; the name
field takes no file and the export path takes it as a path; a row of the list dragged onto a
folder's row moves its file; and a folder dragged from the tree onto another takes everything in
it along, the material's sound still the same asset. Then the app's own doors, which no gesture
reaches: a rename keeps the asset, a name that would leave the folder is refused, a folder is not
put into its own child - as a copy either, which the OS would not refuse and would never finish -
and two new folders get two names. And the bar: six folders deep with the window at its floor, in
a path that says one name twice and ends in a name the bar cannot hold - everything on it is inside
it and nothing is over anything else, the folder shown has its crumb and its name is cut to that
crumb, the two levels of one name are two rows of the "..." crumb's menu and a press on the
*second* goes to the deeper folder - and the same path again at the window it opens at. Then
**drags from another application**, as SDL's own drop events - a begin and its positions, then the
files or the text and the complete in one frame, as the OS hands a drop over - carrying what
stands in the directory the selftest is given, beside its project: a file let go on a folder of
the tree is copied into it and is still where it was; a folder let go on the ground of the folder
shown is copied whole, its two symbolic links - one to the folder it stands in - left out and
said; two things at once on a folder's tile; a name that is none here, the directory the project
is in, the project's own folder under its other spelling and a folder of the project onto its own
inside, each refused beside a file that is taken, with the reason said; a picture of the
project's own by the path another application hands over, which Normal map takes as the asset it
is, and then a picture from outside let go on Albedo, which takes nothing and imports nothing -
in that order, so that an answer kept from one drag would be wrong for the next one's file
whichever way it was kept; two pictures of the project's own let go on Albedo at once, which is
nothing to a slot that holds one thing; a symbolic link to itself let go on Albedo, which is
nothing to it and which the log is told of exactly once, three slots having been asked about it;
a `.pdoc` onto the export path; text onto the name, put in where it was let go, and a file there,
which is nothing to it. **Everything it makes is inside the one directory it is given** -
`project`, `outside`, `project_link` (a symbolic link to `project`) and the example's marker,
written first - so one rule covers all of it: the directory is used where it is missing, empty or
marked, and is then removed first, a link in it as itself. **And it starts from the link**, a
second spelling of its own root, so that the one line that makes the root canonical is what all of
that stands on, on every machine; every path the selftest itself makes is said from the directory
it was given and never read off the root, so with that line taken out it still runs, and fails at
the stages that need it. And two things asked outright: a folder copied into its own inside is one
copy of what was in it and holds no copy of the copy, and a symbolic link put into the project is
on disk and is no folder of it - nor is a pipe an asset of it, or a step of a copy's plan, which is
asked of the scan and of the plan and never of a copy: a copy would wait on the pipe for ever. A
pushed drop has no drag pasteboard behind it, so nothing is known of it while it hovers - it is
published for a frame when it is let go, as on every platform that cannot read ahead - and **that a
slot lights under a picture before the release is a hand's to check**, with a file dragged from a
file manager. It runs with the ui's motion off, since a menu on its way in answers where its rows
are in its own space. Exit 0 on pass; a stage that waits on the app gives up after thirty seconds
and says what it was looking at.
