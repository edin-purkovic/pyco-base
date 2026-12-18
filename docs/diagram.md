# diagram - nodes, ports and wires as a value

`namespace pyco::diagram`. A `graph_t` holds a diagram as data, headless:
nodes with ports, joints, the wires between them, a selection, every edit with the events that undo
it, nets as a walk, what a rectangle holds, copies, and the door a graph is written and restored through in
any format, the `.pdoc` form one client of it. A tool builds, reads,
edits and saves a diagram with no window. The view (`ui::begin_diagram` - `docs/ui.md`, "The
diagram view") and the router stand on it and add nothing to it but what they write back.

The one shape serves three kinds of diagram: a node graph (a shader graph, a material), a flow graph
(a state machine, a pipeline) and a schematic (components, pins, nets). What differs between them is
the app's: what a port's `kind` means, which connections its `accepts` allows, what a node draws.

## The value

`graph_t { allocator_t *allocator; _graph_t *_state; }` is a struct the app owns, `nodes::tree_t`'s
shape. `= {}` answers nothing to every read, and the first edit makes its state on `allocator` (null
reads as the default). `graph_free` gives everything back; `graph_clear` empties the records and the
selection and **keeps the counter and the interned names**, so an id is never minted twice in a
graph's life and a name an event points at stays alive.

- **A struct copy aliases** - two `graph_t` over one state. A copy of the value is `copy()`.
- **One writer**; reads from any thread while nothing writes. The router's worker reads a copy.
- **`version(graph)` moves with the records**: every edit, every size and offset written back, every
  undo, redo, restore and successful read. **The selection moves none**, so a cache keyed on the version is
  not thrown away by a click.

```
diagram::graph_t graph = {};
graph.allocator = allocator_default();

diagram::node_description_t description = {};
description.x = 120.0;
description.width = 160.0f;
description.height = 80.0f;
diagram::node_t texture = diagram::add_node(&graph, description);

diagram::port_description_t out = {};
out.node = texture;
out.name = "out";
out.kind = "texture";
out.direction = diagram::direction_t::out;
diagram::port_t texture_out = diagram::add_port(&graph, out);

list_t<diagram::edit_t> edits = {};
list_init(&edits, allocator_default());
// albedo_in: an in port of another node, made the same way
diagram::wire_t wire = diagram::connect(&graph, diagram::endpoint(texture_out), diagram::endpoint(albedo_in),
                                        diagram::shape_t::curve, &edits);
diagram::undo(&graph, edits.data, edits.length); // the whole group, all or nothing
diagram::graph_free(&graph);
```

## Ids

**One id space** for the four kinds, a `uint64_t` minted by the graph from 1 and in order, never
reused, 0 none. **The counter** - `next_id(graph)`, the id the next record is minted with - is kept
beside the records by any format (`graph_records`, `graph_restore`, the `.pdoc` form's `next`), so an id
never repeats across sessions either, and an app keys its own data by it - a node's meaning, a pin's net
name. It is 1 for a graph never edited, kept by `graph_clear`, moved by no undone removal (which puts
back an id under it), and moved past an add redone at or past it (below, "Undo and redo").

**The counter never wraps.** No id is `UINT64_MAX` - the counter past it would be 0, and mint 0 - so
a counter standing there is spent: every edit that would mint is refused whole before it changes
anything, an add answering `{}` as for any record it refuses, and an edit that mints several - `split`,
`own`, a move or a place making jogs, `merge` - refused where the counter cannot mint all of them.

An id is **not a `handle_t`**: the ids live in a file; an undone removal puts back the same id, and a
generation cannot be put back without a stale handle coming alive; and a wire's end names a port or
a joint by one number. They are typed as handles are - `node_t`, `port_t`, `joint_t`, `wire_t`, each
`{uint64_t id}`, and `endpoint_t` made from a port or a joint with `endpoint()` - and a function that
differs only by which is an overload. The selection spans kinds, so it is plain ids, and so is the
list form of `remove`.

An id outlives every edit but its element's removal: a split keeps the wire's id on its from half,
and an undone removal restores the id.

**Order is the ids' order, never a list's position.** The nodes are drawn in id order and a node's
ports stand in id order - the order they were added, which is what `spaced` spreads by. Ids are minted
in order and an undone removal restores its id, so id order puts everything back where it stood with
nothing kept for it.

## The records

Read back by value with `describe`, and walked as spans in id order (`node_list`, `port_list`,
`joint_list`, `wire_list`) valid until the next edit. Places are float64: a diagram has no bound on its
size, and a place 2^40 out is answered exactly.

| record | fields |
|---|---|
| `node_description_t` | `id`; `x, y` (the footprint's top-left); `width, height` (the footprint as drawn, a turned symbol's included); `open_width, open_height` (the open footprint: the size where it is open, kept while it is shut); `frame`; `turn` (clockwise, `rotation_t`); `mirror`; `outline` (`outline_t`, its shape: `none` the view's node as ever; said at `add_node`, changed by `set_outline`, none on a frame); `collapsed`; `is_frame` (said at `add_node`, never after); `pinned` |
| `port_description_t` | `id`; `node` (never changes); `name` (non-empty, once in its node); `kind` (null = untyped); `side`; `placement`; `offset` (the app's, at `at`); `written_offset` (the view's, at `row` and `spaced`); `direction`; `capacity` |
| `joint_description_t` | `id`; `x, y`; `frame` |
| `wire_description_t` | `id`; `from, to` (endpoints); `shape` |

**The open footprint** is the size a node has open: `write_size` writes it with the size
where the node is open and leaves it where the node is shut, so a shut node keeps the size it will have when
it is expanded - what the separation measures an expand against, with no view to draw it open first. It has
two owners as a port's two offsets have: carried by an add and a removal and changed by no event, so an undo
never touches it. `{}` is none yet.

A port's `name` and `kind` are **interned** by the graph: the pointer is the graph's, alive until
`graph_free`. A `frame` is a node with `is_frame` round its members - nodes and joints, which move with
it. A frame has no ports; a member's frame exists, is a frame, and holds no cycle.

**A wire runs from no in port and to no out port**: `connect` and `reconnect` swap ends given the
other way round, so `from` is an out port, a both port or a joint, and `to` an in port, a both port or
a joint. A joint with two wires is a reroute point; with three or more, a junction. **A joint whose wires are
exactly two, both `straight`, is a bend**: a **run** is the chain of straight wires through
bends from one end that is no bend to the other - a port, a junction or a loose end - what a person sees as one
drawn wire. The value gains no field for it, so a joint of two straight wires in any file is a bend
when it is read.

`can_connect` says why two endpoints do not connect - `missing`, `same_end`, `two_outs`, `two_ins`,
`already_wired` (either way round), `full` (a port of capacity one holding a wire) - and `connects`
when they do. A refusal is told, never logged. A port's `kind` is checked by the app (its `accepts`),
not here.

## Where a port stands

`place(graph, port, flow, &out)` is one function for the view, the router and an app with no view:
the side as drawn and the point, in diagram units. `place(node, port, flow, offset)` is the same mapping
with every number handed over - the footprint and the offset a view measured this
frame - so the view and the value cannot disagree about which side a port stands on. A port's offset runs along its side of the node
as unturned, from the side's start (the top of a left or right side, the left of a top or bottom one);
that place is **mirrored across the node's vertical axis first, then turned clockwise** by the node's
turn, over the footprint - whose unturned extents are its own, swapped under a quarter or three
quarters. An `automatic` side is the flow's - an in port the leading side, an out port the trailing
one, a both port the leading - and the flow (`across` or `down`) is an argument, being the view's
setting and not the value's.

`placement` says whose offset it is, and **the two are two fields**: an `at` port stands at `offset`, the
app's (a schematic's pin on the grid - set by `add_port` and `set_offset`, carried by every event); a
`row` or `spaced` port stands at `written_offset`, the view's (written back by `write_offset` and
changed by no event). So a pin turned `spaced`, placed by the view, and the turn undone stands where
the app put it again, the view's place kept for the next time it is spaced - one field with two owners
was the view's number left in the app's.

## Outlines

A node's `outline` is the shape a flowchart draws it as, each with its ISO 5807 meaning:
`rectangle` (a process), `rounded` (an alternate process), `pill` (a terminator), `diamond` (a decision),
`parallelogram` (data, its top edge leaning right), `hexagon` (a preparation), `document` (its foot a wave),
`cylinder` (stored data), `subroutine` (a predefined process, a bar inside each side) and `ellipse` (a
connector). `none` is the view's node as ever. It is a closed set and the value's own, so `place()`, the
router and the `.pdoc` form agree with no view.

**An outline is a function of its footprint alone** - the outline, the width and the height as unturned -
never of its words, and stands where the record does, mirrored and turned by `place()`'s own mapping. Its
constants are in `pyco_base.h`: the words' padding (`OUTLINE_PADDING_X`, `_Y`), a rounded corner
(`OUTLINE_CORNER`, units), a parallelogram's slant and a hexagon's points (`OUTLINE_SLANT`, `OUTLINE_POINT`,
fractions of the height), a document's foot (`OUTLINE_FOOT`, of the height), a cylinder's caps (`OUTLINE_CAP`,
of the width) and a subroutine's bars (`OUTLINE_BAR`, units). One source answers four things:

- **`outline_points(node, tolerance, &out)`**: the outline as a closed polyline in diagram units, its curves
  flattened to within `tolerance` units, its first point not repeated.
- **`outline_lines(node, tolerance, &out)`**: what it draws inside - a subroutine's two bars, a cylinder's front
  edge - as runs between non-finite points, `ui::add_stroke`'s gaps.
- **`outline_inner(node)`**: the rectangle its words stand in, inside the outline with the padding round it,
  where the record stands; and **`outline_footprint(outline, inner_width, inner_height, &width, &height)`**, its
  inverse unturned - the footprint round words of that size, what a view sizes a node by.
- **`outline_holds(node, x, y)`**: whether it holds a point, its edge included.

**On a node with an outline a port stands on it**: where its side's offset line first meets the outline coming in
from that side, unturned - a diamond's left port at the middle on its vertex, a parallelogram's on its slant -
then mirrored and turned as any port. An offset past its side is held to it. A label, placed by the same
mapping, stands off the outline. **The router routes from there as it does from any end inside its own
obstacle**: the lead runs out along the side's normal across the footprint to the grown edge, and
`route_overlaps` takes that lead for what it is (below).

`set_outline(graph, node, outline)` is one event, undone and redone as any other. An outline on a frame is
refused at `add_node`, at `set_outline` and in an event an undo or a redo would apply - told, never logged, as
every refused edit is - and by `graph_restore` and as a row of the `.pdoc` form, with its line.

## Edits and their events

Every edit takes a trailing `list_t<edit_t> *edits` (null tells nobody) and appends **one event per
record it changed**, in the order it changed them. An event is `edit_t { element, before, after }`,
each side every field of the four kinds in one flat record; `before.id` is 0 for an add and
`after.id` 0 for a removal. Three rules hold every edit up:

1. **Every event stands on the ones before it**: the invariants hold after each, applied in order and
   undone in reverse - an add comes before anything that names it, a removal after everything that
   names it, and a capacity is freed before it is taken.
2. **Undo writes back what the event changed and nothing else**: for a change, the fields where
   `before` and `after` differ; for an add or a removal, the whole record. A size the view wrote back
   between an edit and its undo is the size the undo leaves.
3. **An edit that changes nothing tells nothing** and moves no version.

A refused edit changes nothing, appends nothing and answers `{}` or false - told, never logged.

| edit | its events, in order |
|---|---|
| `add_node`, `add_port`, `add_joint`, `connect` | the record added |
| `remove(node)` | a frame's members handed to its own frame (nodes, then joints); its wires; its ports; the node. Its joints stay |
| `remove(port)` | its wires, then the port |
| `remove(graph, joint, flow)` | with exactly two wires it **closes up**: the other wire removed, the older (the lower id) changed to end where the other did, the joint removed - unless the wire that makes is one `connect` refuses, when its wires go and then the joint. **A corner keeps its run square**: a bend whose two pieces are axis-aligned, of some length, on different axes takes out its step instead - with a corner Q across one of its pieces, the riser, one of the two parallel pieces either side moves across onto the other's line, its outer stop (a corner too) sliding along its other piece, and the two corners go, the parallel pieces one wire. A way is not taken where the sliding stop would reach or pass the stop beyond it; of those left, at most four, the least area swept (the riser's length times the moved piece's), ties to the riser on the run's `from` side, then to the moved piece on that side. **A bump** - the sliding stop landing on the other outer stop - goes whole where the two stops' other pieces run on through the point, never where they would fold back: the sliding stop goes too, and the stop it met, a bend now between two pieces on one line, closes up. A ring takes the same rule round. **A port is read where it stands** - where `place` puts it under `flow`, as `move` reads it - so a slide toward a port stops short of its place, and a bump lands on a port only at its place. Events: the slide, the other merged pieces removed, the oldest kept and changed to end at the two outer stops, the corners removed. No way, or a wire `connect` refuses, and it closes up as before: a single corner between two ends, a Z between two ports |
| `remove(graph, ids, count, flow)` | as removing them one at a time would: the wires named, the nodes, the ports, the joints, each in id order and each once - in one pass |
| `tidy(graph, ids, count, flow)` | **a run tidied**: bends closed up as `remove(joint)` closes a joint of two wires, never with a step: the other wire removed, the older changed, the joint removed. **Every id reads something**: a joint itself and the bends a piece from it, a node the bends a piece from its ports, a port the bends a piece from it, a wire the bends at its two ends. A joint named closes where it goes on in line - its two pieces on one axis, its neighbours either side of it - where it stands on a neighbour (a piece of no length; on a port's, at its place under `flow`), and where it **folds** - its two pieces on one axis back over each other, its neighbours on one side of it. A bend only reached closes where it stands on a neighbour or folds, never for being in line: an untouched point in line is one the person put there. A joint a bend closed up stood on is taken as named too, the two neighbours of a bend closed as a fold or as no length as reached, and passes repeat until one closes none, each in id order. A fold closes at its bend, so the run ends where its end stands - a tidy never removes a run's end, and a piece of no length between two ends stays; a pin and a junction are no bends. The view's pen tidies its drawing at its commit, and a drag let go and an arrow the joints and nodes their move changed, in the gesture's one step |
| `move(graph, ids, count, dx, dy, flow)` | the nodes and joints named and every frame's members, transitively, each once, then **the bends that keep a run square**: a run whose two ends both move moves whole; else the bend next to each end that moves - a port's node, a junction, a loose end or a bend named - follows by the part of the delta across that segment where it is axis-aligned, sliding along its other one, and nothing further down the run moves. **A bend in line passes the pull on**: where the follower's two segments lie on one axis the next bend follows too, along the line through every such bend to the first that is not, which follows and slides - so a bend in line changes nothing a move does wherever its line ends in a corner. That pull is a joint's drag's in the view; **a segment dragged across moves alone**, its ends standing behind a jog where `move` would carry the line on - a bend in line among them - and so it hands `move` only what its own rule moves (`docs/ui.md`). A stop that moves by the same delta (a bend named, an end whose node moves) stops the pull before it. **Every run stays square** (where 2d left the piece at the moved stop slanted): a line that reaches an end it cannot carry leaves that end where it stands and makes a jog there - at a port whose node stays, a lead standing `ORTHOGONAL_LEAD` units out along its normal and a joint off it moving with the line; at a joint some other wire holds - a straight wire not leaving it along the pull - a joint off it moving with the line. A joint every other wire at which leaves along the pull, a loose end among them, moves with the line (an end's own test; a wire not straight is routed again wherever its end goes, and holds nothing back). A run of one piece pulls too: a straight wire from pin to pin, one node moved across it, jogs at the far pin. A line two stops pull by different deltas - the separation's places, align's - follows the first in the run's order from its `from` end, and the stop further along makes its jog as an end that stands. The jogs are made once every place is written, joints first, the line's piece moved off the end onto the joint that moves, each record touched once; a move's later frames slide the jog's joint, making no second. A ring takes the same rule round, and a run from a port back to the same port moves whole with its node. **A port is read where it stands** - where `place` puts it under `flow`, explicit as `place` takes it, which an automatic side needs - never anywhere across its node's footprint, which read a piece from a pin level with it wherever its far end stood in the node's rows. The separation's places keep runs square the same way, each node by its own delta. **What follows a stop takes its coordinate as written**: a joint's, or a port's new place on its moved node - the two share it, the piece between on its axis, and keep sharing it exactly - so do the bends a line through bends in line carries - where its own plus the delta can miss it by an ulp near an axis's zero. A run moving whole takes its joint ends' written coordinates first, along their lines, and the rest by the delta. A piece drawn slanted has no axis and stays as drawn |
| `move_to(graph, ids, count, anchor, x, y, flow)` | **a move that lands**: what `move` moves, so that `anchor` - one of it, a node by its corner or a joint by its point - stands at `x`, `y` exactly. Every coordinate of what moves that equals the anchor's on an axis lands on the anchor's new one; the rest move by the anchor's delta, and the runs are kept square as `move` keeps them, a whole run's bends landing the same way. `align` and `distribute` place each item as the anchor of what it carries. The view's drag puts its grabbed record down this way, on whatever its grid or a guide landed. Refused - false, nothing changed - for an anchor not among what moves: not named, not in a frame named, a port, or nothing |
| `carried(graph, ids, count, flow, &out)` | **no edit**: what a `move` of these takes along - they, every frame's members, and the bends that follow to keep their runs square, by `move`'s own rule as a move across both axes would - appended in id order, each once; a bend whose piece is slanted follows nothing and is not taken, nor is a jog a move would make. A view's guides leave it out of what a drag lines up with |
| `align(graph, ids, count, alignment, flow)` | the nodes and joints named - a node or a frame by its footprint, a joint a box of no size - each once, one whose frame is named at any depth moving with it and not lined up on its own, each put on the selection's own bounds: `left`, `right`, `top`, `bottom` its extreme edges, `center` and `middle` its centre (never the mean of the items'). Each item by its own delta, its frame's members carried by it, as one session of move events keeping runs square by each mover's own delta (the separation's places). A frame keeps its size; a pinned node moves. Fewer than two items is no edit |
| `distribute(graph, ids, count, axis, flow)` | equal gaps along `across` or `down`: the items in the order of their left (top) edges, ties by the other edge and then by size; the first and the last stand, the rest spaced between the first's left edge and the last's right edge - a gap negative where the items are wider than that span. Moved as `align` moves; fewer than three items is no edit |
| `set_frame` | each node and joint moved into the frame; refused whole for a frame that is no frame or a cycle |
| `split` | the joint added, the wire changed to end at it (its id kept on its from half), the second half added in the wire's shape |
| `own(graph, wire, points, count)` | a wire made a run through bends at `points`, its corners in order: the bends added (in the frame the wire's two ends share), the wire changed to `straight` and to end at the first (its id kept), the pieces added. A route the router drew, its corners handed over, is drawn as it was |
| `release(graph, wire, shape)` | the run `wire` is one of made one wire of `shape` between its two ends: its other wires removed, the run's first wire (its id the run's) changed, its bends removed; refused for a wire not straight and for ends a wire may not join |
| `resize` | a frame's footprint - its corner and its size, the person's and so an edit (refused for any other node); its members stand where they are, so a frame resized by its left or top edge moves its corner and nothing it holds |
| `set_collapsed`, `set_turn`, `set_pinned`, `set_shape`, `reconnect` | the record changed |
| `set_port` | name, kind, side, placement, direction and capacity - refused for a name another port of the node has, a capacity under the wires it holds, and a direction under which a wire it holds would break a rule: no wire is turned round for it |
| `set_offset` | an `at` port's offset (refused for any other) |
| `merge` | the nodes, ports, joints and wires added, then the frames set |

**The view's write-backs are no edits**: `write_size` (a node's drawn footprint; refused for a frame)
and `write_offset` (a `row` or `spaced` port's `written_offset`, never its `offset`; refused for
`at`) move the version where the value moves and tell nobody.

## Undo and redo

`undo(graph, edits, count)` writes a group back, newest first; `redo(graph, edits, count)` writes it
again, in order. An app's undo is its group of events - the view's `committed` - and the one-event
doors are a group of one.

- Each event is asked of the value the ones before it left, and is refused for a record missing, an id
  to restore in use, and an invariant it would break - the one rule (below, "A graph in any format").
- **An id restored at or past the counter moves the counter past it**: it was never minted in this
  graph, so it stays unique. That is what lets a journal of events be replayed onto a copy saved
  before them - crash recovery, a redo log against a snapshot - every id they add being past that
  copy's counter.
- **All or nothing**: a refusal puts back every event the group had applied, and the value, its
  version, its counter and its selection are what they were.
- A group that applies moves the version once and costs one pass however many records it puts back:
  undoing the removal of ten thousand nodes is one group.
- Undoing everything never takes the **counter** back - an id is never minted twice. So a graph undone
  whole holds the records it began with and a counter past them.
- A port's name and kind are interned by text into the graph undo writes, so events kept from one graph
  may be applied to a copy of it, and that copy outlives the first.

## The selection

Sorted, deduplicated ids of nodes, joints and wires, and `active` - 0 or an id of the three, selected or
not, as `ui::tree_t`'s cursor is. `select` passes over ports and ids the graph does not hold. A removal
drops its ids and an active it names; an undone removal puts the record back and not its selection.
`copy` keeps it; a restore empties it, and the `.pdoc` form has none of it. No version.

## Walks

- **`net(graph, start, &out)`**: the connected part of the graph whose vertices are the endpoints and
  whose edges are the wires, from a port, a joint or a wire - through a port's other wires, never
  through a node to its other ports. Appended to `out` sorted. A net is asked, never stored.
- **`within(graph, x, y, width, height, wholly, &out)`**: the nodes and joints wholly inside the
  rectangle, or touching it where `wholly` is false (its edges count), by each node's footprint;
  appended in id order. A wire is not the value's to hit.
- **`run_of(graph, wire, &wires, &run)`**: the run a straight wire is one of, its wires
  in order and `run_t { id, from, to }` - from the end whose wire has the lower id, which is the run's id; a
  ring of bends, with no end, from its least wire's `from`. **`is_bend(graph, joint)`**. Each costs the run's
  length, never the graph's size.

## Copies

- **`copy(from, &to)`**: the whole value onto `to`'s allocator - ids, counter, names, selection. Undo
  by copy.
- **`extract(from, ids, count, &to)`**: the nodes named with all their ports, the joints named, and the
  wires whose two ends are both inside, ids kept; a member whose frame is not inside leaves it. What
  the clipboard carries.
- **`merge(&into, from, dx, dy, &map, &edits)`**: paste - every record of `from` minted fresh in
  `into`, its places offset and its frames remapped; `map` is given each old id's new one, by which the
  app copies each node's meaning.

## The guides' geometry

`snap_guides(moving, candidates, count, distance, out)` is what a view's guides ask while a thing
is dragged, one pure function of boxes and points - no graph, no view - so a case asks it as the view does.

- **What moves** (`guide_moving_t`) is one box and some points: the box the selection's bounds (a node moving alone,
  its own box), the points the grabbed node's ports - or, in a point drag (`boxed` false), the point alone.
- **The candidates** (`guide_candidate_t`) are boxes - a node's footprint - and points - a port, a joint (`point`).
- **Per axis** the box's three lines (left, centre, right; top, middle, bottom) are matched against each candidate
  box's three, and each moving point against each candidate point and each candidate box's three lines. The box's
  lines never meet a point.
- **Equal gaps**: the box's gap to its nearest neighbour on either side in its row - the candidate boxes it overlaps
  on the other axis, in order along this one - is matched against every gap between two of the row's boxes next to
  each other with none reaching between them, but the gap the box stands in. As Figma does.
- **The nearest within `distance`** (diagram units, inclusive) wins. **Ties by geometry, never an id**: a line before a
  gap, then the candidate nearer across the other axis, then the correction toward the start (left, up), then the
  candidate's place across, then along.
- **What it answers** (`guides_t`, its two lists initialised by the caller on its allocator and emptied first): the
  correction on each axis (`dx`, `dy`, 0 where nothing snaps, and `snapped_x`, `snapped_y`); **where the winning line
  lands** (`from_x`, `at_x`, `from_y`, `at_y`, 0 where nothing snaps) - `from` that moving line's
  coordinate as given (a start, a centre `start + size * 0.5`, an end `start + size`, a point) and `at` the candidate's it
  lands on, to the bit, so a caller puts what stands on `from` at `at` exactly and moves the rest by the correction, where
  `from + d` misses `at` near an axis's zero; for an equal gap, `from` the moving box's start and `at` that start
  corrected; the lines to draw -
  every moving line the correction lands exactly on a candidate's, one line a place, spanning across the other axis
  what moves (moved on both axes) and every candidate on it; and on an axis an equal gap won, the gap marks - the
  box's own gap and every gap of its row of that size, each marked at the middle of its two boxes' overlap.
- **What it costs**: the lines are linear in the candidates; the equal gaps O(r log r) over the r candidates of the
  box's row, which a view bounds by what it shows.

## A graph in any format

An app's own format - a database row a record, a binary file, a format of its own - keeps
the value as records and its counter beside them:

- **`graph_records(graph)`** hands out `graph_records_t { next, nodes, node_count, ports, port_count, joints,
  joint_count, wires, wire_count }` - `next_id` and the four lists in id order, spans valid until the next edit.
- **`graph_restore(records, &graph)`** makes a graph of them, the whole value replaced, **all or nothing**: a
  restore refused leaves the caller's records, version, counter and selection as they were; one that is not
  leaves the records - in any order given, kept in id order - with the selection empty and the version moved
  once. **The caller's graph is kept**, as `copy` keeps it: a struct copy aliasing it stays an alias, and the
  names its events from before point at stay alive. A port's `name` and `kind` are interned, so the caller's
  strings need not outlive the call.
- **`next` 0 reads as just past the highest id given** - the best an app whose format never kept a counter has,
  and not the promise: an id removed before the save can be minted again after the load. A format that keeps
  the counter keeps `next_id`.

**One rule, asked by every door.** Every record restored is asked what every add asks, what undo and redo ask
of a record they put back or change, and what the cases' check asks of every record standing - one function,
so a custom format gets every check by construction and no copy of a rule can drift from another. Refused
through `error()`, the record named by its kind and its id (`diagram: port 12: a port's name twice in its
node`):

- an id 0, twice across the kinds, at or past `next` (the door's own, asked against the records given), or
  `UINT64_MAX`;
- a place, a size or an offset that is not finite - a NaN from a format would poison the router and the
  separation; a side, a placement, a direction, a capacity, a shape or an outline past its set. A node's `turn`
  is read modulo four wherever it is read, as `rotation_t` is everywhere, and is never refused;
- a port whose node is missing or a frame, a name empty or twice in a node;
- a wire whose end is missing or its other end, out to out, in to in, from an in port or to an out port, a
  capacity exceeded, a pair twice;
- a frame missing, no frame, or in a cycle; a frame with an outline.

The non-finite numbers and the words past their sets are refused by every edit too - an add, `move` and
`move_to`, `resize`, `set_offset`, `set_shape`, `set_outline`, `split`, `own`, `release`, `merge`, the
write-backs - so no edit makes a value the rule would refuse, and a redo of an edit always applies.

## The `.pdoc` form

`graph_write(record, graph)` fills one record the app adds where it likes, so its own records keyed by
node id stand beside it; `graph_read(record, &graph)` reads one. **It is one client of the door**:
written through `graph_records`, and read by handing its rows to `graph_restore`'s core.

```
diagram material
- next: 12
- nodes:
| 1, 120, 40, 160, 80, 160, 80, false, none, false, 0, false, false, none
- ports:
| 2, 1, "out", right, spaced, 0, 40, "texture", out, any
- joints:
| 7, 300, 120, 0
- wires:
| 9, 2, 7, curve
```

A node's row is `id x y width height open_width open_height collapsed turn mirror frame is_frame pinned outline`, a port's
`id node name side placement offset written_offset kind direction capacity`, a joint's `id x y frame` and a wire's
`id from to shape`; a kind of null is written `""`. The selection, a route, a meaning and the version
are none of it. Written, read and written again, byte for byte.

**A read is a restore**: all or nothing, the caller's graph kept, rows in any order, and every refusal of the
door's - but said with the file's path and the row's line, through `error()`. Before the door, the form refuses
its own: a key or a word unknown, and `next` missing or 0 - the form always keeps its counter. A node row of the
form before outlines - one word short - is refused as any short row is.

## The router

**Right-angle routes round the nodes**, headless: obstacles - an id and a rectangle -
and connectors - an id and two ends - in, a polyline per connector out, each running round the obstacles
with few bends, wires of different nets pulled apart where they would run on one line, and the marks where
they cross or one net's wires part. `router_t` is a value the caller owns (`= {}` routes nothing,
`router_copy` what a worker routes on, `router_free`). Pure over its input: the same input routes to the
same bits on any thread, and **ties are broken by geometry** - cost, then where - never by an id, but for
two connectors of different nets whose ends stand at the same points with the same sides.

**A refused room**. Every room a call makes - its input's, its searches', its passes', its marks' - is
made through one latch in the router, so a refusal anywhere is seen. `route` then answers false, and the router is
**as it was or empty, never between**: a refusal before the router begins to change (its input and its searches)
keeps what it routed last, and one after (its passes and its marks) empties it, so the next call routes from nothing.
`router_statistics(router).refused` says so, and everything else in it is 0. The router says nothing itself; its
caller says it once and asks again. `router_copy` answers false with `to` empty - every list of a copy is its own,
never the source's - and `route_input` false with each list at the length it had. `route_searches` answers every
connector when its own room is refused: the larger answer, which hands a large routing to a worker.

**A channel too large**. A channel - a line's members that touch one another, each pair of different
nets held apart - is ordered by four tables of its pairs, 34 bytes a pair, so its variables are held to
`ROUTER_MAXIMUM_CHANNEL_ELEMENTS` (1,024: 35.7 MB of tables; 570 MB at 4,096), a constant in pyco_base.h beside the
router's others, which a build may raise to 21,845 at the most - where a product of a channel's count still fits its
uint32, as a `static_assert` in router.cpp holds. It is checked where a channel's count is
first known, before anything is sized by it; past it, `route` answers false as for a refused room - the router emptied,
the next call from nothing - and `router_statistics(router)` says `refused` **and** `channel_too_large`: asking again
with the same input refuses again. `largest_channel` says how near a call came to it. **What a person sees**: the
diagram view draws every wire by its own shape, unrouted, says once that a channel holds more wires than the router
orders, and asks the router again only when the diagram or its options change - never each frame, as it does after a
refused room.

**The input.** `route(router, obstacles, count, connectors, count, options)` is the router's own: an end
is an id (two connectors on one end id are one net, a conductor that may run on itself), the obstacle it
belongs to and a side. **The graph's door**, one for a view and an app with no view:
`route_input(graph, options, &obstacles, &connectors)` - every node that is no frame an obstacle by its
record's footprint, and every `orthogonal` wire a connector, a port's end its record's `place()` with its
node as its obstacle, a joint's its record, free; `route(router, graph, options)` is that and then the
route; any list may be null, to build the others alone. Curves are no connectors, and straight wires are runs.

**Runs the person drew**: `route(router, obstacles, count, connectors, count, runs,
count, options)` takes `route_run_t { id, from, to, points, count }` - its id the run's, its end ids joining
it to the nets, its points its ends and bends - and the door's `route_input(..., &runs, &run_points)` hands
every run of the graph's straight wires, each walked once. A run is **fixed and never searched**, kept while
its ends and points are the same: its axis-aligned pieces are members of their lines at their own place,
the other nets' segments ordered against them by what each order crosses - the walk reads every piece of a
run as pinned, as a lead's - and held off them at the spacing; it takes hops and dots as a route does, and
`routed` answers its points. A slanted piece is
on no line and is drawn over, as a curve is. Two runs of two nets drawn on one line are residue. A run's id
that is a connector's is the connector's.
`router_options_t { flow, grid, margin, spacing,
bend_penalty, expansions }`: an obstacle grown by the margin is rounded outward to the grid
(`ROUTER_GRID`), so a route does not flip with a size written back at another zoom.

**One rule for an end**: a connector leaves an end along its side's outward normal for at least the margin
- its **lead**, out to its own obstacle's grown edge - and the obstacle the end belongs to blocks everything
of that connector but its lead; any other obstacle that holds the end, or the lead's far point, does not
block that connector at all (nodes that overlap, a joint dropped inside a node, a port boxed in). An
`automatic` side is a **free** end - a joint: no lead, and the route leaves and arrives by whichever side
the search finds best.

**Two obstacles touching a line from either side are a corridor of no width**, a wall to a route - **but the
seam between a connector's own two obstacles is its own way**. Grown and rounded
outward, the from end's obstacle's edge can be the to end's - two shapes of a flowchart's column a lead and a
margin apart - and both leads' far points then stand on that seam, the only way between them. Where its from
end's obstacle touches the line on one side and its to end's on the other, and nothing else touches it, the
connector runs along it; to every other connector it is a wall, and so is a corridor of one owner and a third
obstacle. Two connectors between the same two touching obstacles whose stretches along the seam overlap share
it - no nudge parts a channel of no width - and `route_overlaps` says `shared`. **A way in sealed by the shape
standing over it** - its lead's far point on the seam between its own obstacle and that third shape - is
reached by the wire from that shape alone, and stays unrouted for every other: left
for the crossing minimiser, whose worth judgement opening such a seam needs.

**The search** is A* over the lines the obstacles' grown edges and the ends make, its costs fixed point so
equal costs tie exactly. It runs in **rounds**: a round's bound B is the cheapest a route could be and then
that plus a bend's penalty doubled each round, and it searches only the lines and blockers of the
obstacles that meet the region a route of cost B could reach - every point p with |s - p| + |p - t| no more
than B, s and t its ends past their leads. A goal is taken only at a cost within the bound; a round that cut
nothing and found no way means there is none. `expansions` (`ROUTER_EXPANSIONS`) caps a connector's states
over all its rounds; past it the connector is unrouted.

**Incremental, to the bit**: the router keeps its last input by id and routes again only the connectors a
change can reach - one whose ends changed, or whose last round's region a moved, added or removed obstacle
meets. **Every verdict watches its last round's region**, a route and a "no way" alike, so the result is
what routing from nothing gives, bit for bit.

**Nudging**: two passes over each route's search path - its segments down, then its segments across. **A
channel is the segments of one line that touch** - overlap, or meet end to end, since two nets that meet at
a point read as one joined to the other - and one VPSC solve per channel puts each segment as near where it
stands as the separations let it, the spacing halved where the room is short. **The order is the one that
crosses least**: two members are priced by the stretch their routes share, walked out of
the line both ways round every corner both turn - each piece the orders its walls allow, each end the side its
routes leave on - or by the kiss where they meet end to end and both turn; the channel is ordered to give away
least against the orders the walls force, by the crossings, then the room the first pass would take from the
second, then each wanted order reversed - exactly by subsets for a part of up to `ROUTER_EXACT_ORDER` (12)
members whose wanted orders reach one another, past that by a rule and adjacent swaps. A route coming back to
its own end on the line is priced as it is placed, a member between its segment and that end crossed by its
jog. **Room over order**: where the order chosen does not fit, the order by room, which fits wherever any does;
only a channel no order fits stays as routed - two nets on one line where neither can move, the residue. **The
first pass reads the room it takes**: a segment down sent off its line lengthens its segments across, and past a
grown edge ending at their corner that walls them in the second pass. A segment down that must leave one way has
its walk read those walls; and on a line whose members have such moves - its **movers** - who moves is chosen:
each mover sent west, left on the line or sent east, its pairs priced with the moves made - a pair the moves
leave on one line at the walk's price alone - and each move's cost across the second pass charged once, the
cheapest the solve realises as it is priced taken, exactly up to `ROUTER_EXACT_MOVERS` (6) movers. Everything
else is a wall a
quarter of the way to it: the nearest segment of another line that overlaps, its route's own segments two
along, other nets' ends and their leads' far points beside it, the ends the first pass keeps apart (a route's
own end, where a lead leaves or a joint stands, among them), the obstacles' grown edges.
**Only a lead is pinned**: a run past a lead and a joint's last segment move, joined to the lead's far
point or the joint by a jog. **What stands on a line** - another net's lead lying on it, a lead's two ends, a
joint - is in the channel's order and solve, held where it is, one place a member is below or above whole: a
segment touching one leaves the line the spacing from it, as from a segment of another net, to the side that
crosses less. One with no room either side stays on it. A wall and what stands are held to the bit, and so is
all held against them. A channel is solved in its line's own frame, every wall read as how far off the line,
so nudging is a function of the scene's shape and not of where it stands: a diagram 2^36 grids out is nudged
as at the origin, to what float64 says there. A call solves only the lines that can have changed - and, the
first pass's walk reading a route's other lines, every line down of a route on one of them; every line down of a
route with a segment across touching an obstacle's edge that moved, came or went, the walk reading walls there;
and, a move's price reading the lines across it lengthens segments into, the lines where a route's moves are
priced when a line across it is on took or lost a segment.

**The marks** (`route_marks`, sorted by kind, then x, then y, then connector): a **hop** where two nets cross, naming the
wire running across (along x) - one mark for each wire running across a site, whatever runs down it there;
a **dot** where one net's wires part away from an end, named by the least connector of the pairs that part
at that place. Dots are kept by place, and every place a changed or gone route held is asked again.

`routed(router, connector, &count)` is a connector's route, its `from` end to its `to` end, a span valid
until the next `route()`. **`route_overlaps(routes, count, obstacles, count, &out)`** names what a set of
polylines does wrong, from the geometry alone - `shared`, two routes of different nets on one line over a
stretch, and `through`, a route through an obstacle - for any router's output, a test's or an app's. **An
end's lead is the router's rule there too**: a `route_polyline_t` says the obstacle each end belongs
to (`from_obstacle`, `to_obstacle`, `route_end_t::obstacle`'s twins, 0 none), and a route's first run out of
that obstacle from an end inside it, and its last run into it, are no `through` of it - a port on an outline
stands inside its node's footprint. Back into its own obstacle after it left is a `through` as ever.
`router_statistics(router)`: `connectors`, `searched` (routed again this call), `unrouted`, `expansions`,
`nudged` (segments off where the search left them, over the whole diagram), `largest` (the most states one
connector's searches took), and of the lines this call solved: `orders_exact` and `orders_heuristic` (parts of
a line's orders that close a cycle, ordered exactly and, past `ROUTER_EXACT_ORDER` members, by a rule that is
not always the least), `largest_order` (members of the largest), `room_repairs` (channels whose chosen order
did not fit and took the order by room), `mover_channels` and `largest_movers` (first-pass channels with movers,
and the most on one), `movers_unpriced` (those past `ROUTER_EXACT_MOVERS`, their moves priced by the walk alone)
and `corner_drops` (those whose assignment of who moves was dropped: none fits, or no solve meets it). **`route_searches(router, obstacles, count, connectors, count, options)`** is how
many connectors a `route()` of that input would search - `route()`'s own test, one function for the two,
nothing searched or kept - which a view asks before it routes on the main thread or hands the call to a worker
(`docs/ui.md`, "The diagram view").

Measured by `pyco-base-tests`' capacity case, release, a node graph of four ports a side, four runs
(the far points among the ends): from nothing 10.8 to 12.0 us a connector below a thousand wires
and 15.3 to 15.6 at ten thousand; a node dragged across a ten-thousand-wire diagram 5.5 to 5.7 ms a frame with
56 connectors searched again; nothing moved 1.4 ms. `ROUTER_WORKER_CONNECTORS` (350) is where a view routes from nothing on a jobs
worker; a drag stays on the main thread whatever the size.

## The separation

**Nodes that overlap moved apart**, headless: Dwyer, Marriott and Stuckey's "Fast Node
Overlap Removal" (Graph Drawing 2005) over the VPSC the router nudges with. **The least movement for the
constraints a scan line chooses** - never the least over every way of clearing, which is NP-hard. Two
passes:

- **Across**, a sweep down: each box kept apart from the neighbours in the line it overlaps less across
  than down, out to the first it does not overlap across, included - the paper's walk, with how far two
  boxes reach into each other measured from the difference of their places, so that two reaching as far
  both ways - common on a grid - go across, wherever the scene stands - and beside it an **order link**
  between the centres of every two boxes an insertion makes adjacent - two that a removal leaves side by
  side are held by the links through the one that left, which add up to what a link of their own would
  say - so that two boxes whose extents overlap down keep their order across whatever pushes them. The
  paper's walk alone breaks that order: a box pushed across another it has no link to (a third of the
  scenes of a randomised model, nothing held).
- **Down**, over the places across: a sweep across, in order of the boxes' centres down and then of the
  centres across they were given, every two free boxes an insertion makes adjacent kept apart, and so
  every two ever adjacent; the **fixed boxes out of the line**, each free box held clear of the fixed one
  before it that reaches furthest down and the one after it that reaches furthest up - two fixed boxes
  that overlap hold nothing apart between them, so a free box chained through them would be held clear of
  the nearer alone.

The gap between two boxes is the margin; a sweep's events, the walk's stop and the fixed extremes take the
**slack** - what the solver calls met: the VPSC's tolerance and the rounding of a place written as a float64
- so that two boxes the margin apart, within it, are touching and not overlapping, and what a separation
left, separated again, moves nothing.

**Trapped**: a free box the fixed boxes leave no room for, decided before each solve so that every solve is
met - its least place the longest path of constraints to it from a fixed box on one side, through free ones
too, its most the same from the other, and trapped where its least passes its most. It is **frozen where
it stands** for that pass, a fixed box of it, and the pass generated again until nothing is newly trapped,
so what gives way clears it. Frozen across, a box is free again down; trapped down, it is left against
what trapped it, overlapping, and the query says so. Two fixed boxes are never constrained to each other.

**One level** is `separate(boxes, count, options, out, corner, allocator)`: `separation_box_t { id, x, y,
width, height, fixed }` in, `separation_place_t { x, y, trapped_x, trapped_y }` out a box, and a
`separation_corner_t { x, y }` every box is held off by the margin, right and down - a pinned frame's
inner edges. **The graph's door**, where every policy lives, as `route_input` is the router's:

- **Levels of siblings**: the top, and each frame's members, a frame one box among its siblings, so a
  frame's own contents are never its overlaps. **Innermost frames first**: a frame is grown after its
  members are separated to hold each one the margin inside its rectangle and clear of its header
  (`separation_options_t::header`, units the view draws there, `{}` none) - a pinned frame right and down
  alone, its members held off its left edge and its header - and is then solved at its own level from
  its grown rectangle, carrying its members.
- **Fixed**: the `held` nodes, the pinned ones and a frame holding one of either at any depth. Never a
  frame for having grown: growth the separation makes is nobody's act. A free node weighs 1.
- A node's footprint is its open footprint where it is open and holds one, else its footprint.
- Membership is not the separation's, and a joint goes with its frame. Places are not snapped.

**The plan over records** - `separation_plan(nodes, node_count, joints, joint_count, held, count, options, &out)` -
is the same plan made from the two arrays a graph's `node_list` and `joint_list` hold, which the graph's plan is
over its own lists: one plan with two doors, as `route_input` and `route` are one router. It is what a worker
plans from - two arrays copied where a graph's whole value, its ports and wires with it, is not (0.014 ms for ten
thousand records against 1.7 ms for the value, release) - and since it takes input no graph guaranteed, it is
checked in O(n) first and refused whole through `error()`, `out` untouched: each list in strictly increasing id
order, no id 0 and none both a node's and a joint's, every frame a record names among the records and a frame,
and no cycle of frames. The view plans its preview over it, with a gesture's membership played on its copy
first (`docs/ui.md`, "Nodes moved apart").

**`separation_plan(graph, held, count, options, &out)`** says where each node and joint whose place would
change would stand - `separation_move_t { id, x, y, width, height }`, a frame at its grown rectangle - in id
order, the very numbers **`separate(&graph, held, count, options, &edits)`** writes: the plan applied, one
event a record that changes, in id order, an app's undo the group. A preview drawn from the plan is what
the release applies.

**A refused room**. Every room a plan makes - its levels', its passes' sorts and walks, the solver's,
its boxes' and places' - is made through a latch on the door's own stack, so a refusal anywhere is seen. Each door then
answers false with **nothing of a plan**: `separation_plan` (both) with `out` at the length it had - never a part of a
plan, its room for the moves asked before the first goes in - `separate(&graph, ...)` with no edit made, the graph as it
was, and the boxes' door with `out` each box where it was given, untrapped, so a caller that does not ask moves
nothing. `node_overlaps` answers false with `out` at the length it had. The separation says nothing itself; its caller
says it once and asks again. What the graph's own edits do with a refused room while they place a plan is theirs.

**What it keeps**, asked by `pyco-base-tests` over seeded scenes: no two siblings nearer than the
margin but a box trapped down against a fixed one or another trapped one, and two fixed ones; the fixed
ones where they stood, to the bit; the order across of every two whose extents overlap down in the input,
and the order down of every two whose extents overlap across after it, a box trapped on that axis and two
fixed ones apart; the same input to the same bits, and boxes permuted the same; **where the scene stands
is nothing to it** - a scene snapped to a grid and moved 2^30 out separates to the same places moved, to
the slack, and the same boxes trapped, its ties decided by the input and never by the rounding at its
magnitude; on a handful of boxes, no movement more than a brute force over the scan line's own constraints
finds; and what a separation left, separated again, moves nothing where it trapped nothing. Where it
trapped a box, a second may find the room the first did not and trap others, a separation being a
function of what it is given: a box trapped across that the pass down carried out of its row is free in
the second and may land on a box trapped down, so a second can leave more pairs too close than the first
did - never one its own trapped flags do not say.

**`node_overlaps(graph, margin, &out)`** names two nodes of one level nearer than the margin on both axes,
by the footprint the separation sees - the third kind of `overlap_t` (`overlap_kind_t { shared, through,
nodes }`), so one list answers a wire sharing a stretch, a wire through a node and two nodes too close. A
gap of exactly the margin is none, within the slack; a margin of 0 asks which overlap.

Measured by `pyco-base-tests`' capacity case, release, nodes of 120 by 90 on a grid a little tighter
than they and their margin, jittered so that most overlap a neighbour, with a frame round every twentieth
node and the one after it and a header of 32; then a node moved onto its neighbour eight frames running
with the plan asked every frame and the node held, and let go (two runs):

| nodes | a whole separation | the held move's plan, a frame | its release | the query |
|---|---|---|---|---|
| 100 | 0.10 to 0.15 ms | 0.064 to 0.072 ms | 0.06 ms | 0.01 ms |
| 1 000 | 4.9 to 5.4 ms | 0.69 to 0.75 ms | 0.67 to 0.72 ms | 0.07 ms |
| 10 000 | 735 to 815 ms | 8.8 to 9.8 ms | 8.8 to 9.8 ms | 1.1 ms |

A whole separation of ten thousand is the solver splitting blocks of thousands of boxes - some 4 600
splits in that grid; the held move is a separation of a diagram the whole one has already cleared.

## What it costs

The value keeps its **adjacency** - an endpoint's wires, a node's ports, a frame's members - written by
the one path every record goes in, out and changes by, so every rule asked of a record costs its degree
and never the size of the graph. An endpoint of degree one or two allocates nothing for it.

Measured by `pyco-base-tests`' capacity case, debug, a chain of nodes with a pin each:

| | 10 000 nodes | 100 000 nodes |
|---|---|---|
| added and wired | 7 ms | 78 ms |
| written (1.4 / 15 MB) | 11 ms | 101 ms |
| read | 27 ms | 305 ms |
| the whole chain's net | 4 ms | 50 ms |
| removed in one pass | 11 ms | 135 ms |
| that removal undone as one group | 9 ms | 92 ms |

Linear throughout: ten times the input is ten to fourteen times the time.
