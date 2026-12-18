# nodes - a typed tree with columnar storage

`namespace pyco::nodes`. A `tree_t` holds nodes; a node is a handle and a type; a
type is a struct the app described column by column at startup, and every node of one type is
stored together, one packed array per column. Nodes form a tree with several roots. An **aspect**
is a set of columns shared by nodes of different types, compacted to the ones whose type opted in.
The transform is the first aspect, and its propagation is written on it the way an app's would be.

The port of an earlier engine's `scene/node.hpp`, which on its own benchmark resolved handles
1.6 to 2.5 x faster than the sparse-set ECS it replaced, generalised where that one had a single
hard-coded case. `examples/survivors` is the game on it.

## Three ideas

1. **A node is a handle plus a type.** `begin_type` / `add_column` / `end_type` describe a struct
   field by field ("enemy has health, speed, damage"); `register_type` is the one-column shortcut.
   Every node of a type is a row in that type's pool, one contiguous array per column, so a loop
   over all enemies' health walks one array (`view`, `column_data`). A handle resolves through the
   slot table by index: one read, then the data.
2. **Nodes form a tree.** `attach` / `detach`, children in authored order, an interned name, one path
   grammar, `clone` and `destroy_subtree` of whole subtrees. Composition is nesting, the Godot shape:
   a weapon is a child of the player, and a level-up attaches a node.
3. **An aspect is columns shared across types.** "Everything that has a position" is one compacted
   array over player, enemy, bullet and gem, so a spatial grid or a renderer sweeps one array. An
   aspect has an order: `parent_first` keeps a parent's row before its descendants' as the tree
   changes, which is what a propagation wants; `subtree` lays the rows out in pre-order, a subtree
   one range. An aspect is storage and order and nothing else: no callback
   per node, no update of its own. A client fetches typed pointers from `aspect_view` once and
   writes its own loop.

## The tree is a value

`tree_t` is a struct the app owns, like `ui::sheet_t` or `map_t`, not a pooled context: an app has
one per scene, per template, per skeleton, per chunk a worker is building. `= {}` is an empty tree
that answers nothing; `tree_init(&tree, allocator)` fills it and `tree_free` releases it, running
every type's release hook first.

```
nodes::tree_t tree;
nodes::tree_init(&tree, allocator_default());

nodes::type_builder_t builder = nodes::begin_type(&tree, "enemy");
nodes::column_t health = nodes::add_column(&builder, "health", sizeof(float32_t), alignof(float32_t), nodes::value_kind_t::float32, &default_health);
nodes::column_t speed = nodes::add_column(&builder, "speed", sizeof(float32_t), alignof(float32_t));
nodes::add_transform(&builder);
nodes::type_t enemy = nodes::end_type(&builder);

nodes::node_t scorpion = nodes::create(&tree, enemy);
*(float32_t *)nodes::field(&tree, scorpion, speed) = 3.0f;
nodes::transform(&tree, scorpion)->position = {4, 0, 0};
nodes::attach(&tree, scorpion, arena);

nodes::update_transforms(&tree);
const matrix4_t *world = nodes::world_matrix(&tree, scorpion);

nodes::view_t rows = nodes::view(&tree, enemy);          // every enemy's first column, packed
float32_t *speeds = (float32_t *)nodes::column_data(&tree, enemy, speed);
```

A node handed to the wrong tree is refused by its generation. A tree is no context and has no slot
to stamp into its handles, so the guard is the generation itself: `tree_init` takes a seed from one
process-wide serial, and a slot's first generation is that seed and the slot's index mixed, so two
trees agree on a slot's generation one time in 2^28 where they would otherwise agree on every slot.
Handles stay the same from run to run for the same order of `tree_init`. `valid` is the answer.

## Handles and zero

A node is `handle_t` with `handle_type_t::node`: 26 bits of index (67 million nodes a tree) and a
28-bit generation - all of the handle's field, since a tree stamps no context into it, so
`handle_context` means nothing of a node. A generation is never 0, and a slot's counts on from
its first and skips 0 when it wraps. `node_t{}` is no node, `type_t{}` no type, `column_t{}` no
column, `aspect_t{}` no aspect; registered things count from 1, so a zeroed struct never names
anything by accident. Compare nodes with `equals`.

A column knows its owner. `column_t` carries the registration that made it - `begin_type` and
`begin_aspect` take the tree's next ticket, one sequence for both - so a column of one type asked
of a node of another, or of an aspect, is refused with `set_error` naming both, where it would
otherwise answer that node's bytes at the index; `{}` stays a silent miss. Two trees registered
by the same calls in the same order hand out equal columns, so a template tree's columns work in
the scene (the transform aspect, registered the first time `add_transform` is called, takes its
ticket inside the open type builder, alike in both); otherwise `find_column` and
`find_aspect_column` answer the tree's own. `data` and `data_const` reach the first column without
a column handle.

The slot is one cache line: generation, type, flags, the type row and the aspect rows, the five
links, the child count and the depth, the version and the name - validating a handle and reaching
its rows read that line alone. `child_count`, `depth` and `root_count` answer what the tree keeps.

## Versions

A version is a counter that moves, never a value to read meaning into: a system remembers one and
asks whether it moved, and skips whatever nobody touched.

| door | moves when |
| --- | --- |
| `version(tree, node)` | the node is reached through a mutable door, a flag or its name changes, or it itself moves: its parent or its place among its siblings (a parent whose children changed, and a sibling whose index shifted, are `structure_version`'s) |
| `type_version(tree, type)` | a node of the type is written through a mutable door or touched, created or destroyed |
| `rows_version(tree, type)` | a row of the type is added, removed or moved: what a held `view_t` and a kept row index are good against |
| `rows_version(tree, aspect)` | the same of an aspect's rows, a reorder included |
| `column_version(tree, column)` | `field`, `data`, `aspect_field` or `transform` reaches a node for the column, or the column is touched |
| `structure_version(tree)` | create, destroy, attach, detach, a move among siblings |

The mutable doors are `data`, `field`, `aspect_field` and `transform`; the `_const` twins move
nothing. A bulk writer - through `column_data`, a view or a raw pointer - says so: `touch(tree,
node)` moves the node's and its type's, `touch(tree, column)` the column's and, when a type owns
it, the type's. `view_t` and `aspect_view_t` carry the `rows_version` they were made at, so an
app's "this view is still good" is one comparison.

**The change tick.** `change_tick(tree)` is now; the tree stamps a row's `ancestry_ticks[row]` when
its node's ancestor chain changes - created, attached, detached, orphaned, cloned in. A client
keeps the tick it last read and asks `tick_after(rows.ancestry_ticks[row], seen)`; any number of
clients read one aspect and none clears anything. The tick advances only when a change follows a
reading - `change_tick` notes that it was read, and the next stamp steps the counter first - so it
counts readings, not changes; changes with no reading between them share a tick. `tick_after` is a
signed difference, so the counter may wrap: a row that has not changed for 2^31 readings reads as
changed - a spurious change, never a missed one. `change_tick` is the owner's call, like
`aspect_view`. A client that never read holds 0, and every row is after it.

## Walking and asking

Every walk is without recursion. Three follow the links and keep no stack, so a loop is a loop and
no callback is in it; the caller changes no structure between two calls, and `{}` as the root is
the forest - every root's subtree in root-list order:

```
for (nodes::node_t node = root; nodes::valid(&tree, node); node = nodes::next_in_subtree(&tree, root, node))
{
    // pre-order, siblings in authored order; next_skipping_children(&tree, root, node) leaves node's subtree out
}
for (nodes::node_t node = nodes::first_children_first(&tree, root); nodes::valid(&tree, node); node = nodes::next_children_first(&tree, root, node))
{
    // post-order: a node after its whole subtree, root last
}
```

`visit(tree, root, function, user_data, order)` calls back at each node, and the callback answers:
`visit_result_t::next`, `skip_children` (pre-order: not into this node's children) or `stop`; `each`
honours `stop`. `visit_order_t::children_first` takes its order whole before the first call.

The questions a component system asks: `child_of_type(tree, entity, type)` (the first direct child
of the type - a component asked of its entity), `ancestor_of_type(tree, component, type)` (the entity
asked by its component), `is_ancestor` (strictly above, at most the depths' difference in steps),
`depth`, `sibling_index`, `root_of` and `root_count`. `attach_before(tree, child, sibling)` puts a node
just before another, under its parent or among the roots, and `attach_at(tree, child, parent, index)`
at a place among a parent's children - one change each, where an attach and a move would be two.

**Enabled, a row.** `set_enabled` flags a node; a node whose ancestor is disabled is flagged disabled
from above, and `set_enabled` walks the subtree when the answer for it changes - down to a node
disabled itself, under which nothing changes - as the walk every reparent makes keeps it.
`enabled_in_hierarchy` is the two flags, with no walk to the root, and `view_t::enabled` and
`aspect_view_t::enabled` are the answer a row - 1 where the node and every ancestor is enabled - so
a sweep skips a disabled subtree's rows without asking. The tree still acts on none of it.

## Destroying

`destroy` orphans a node's children to the root list; `destroy_subtree` takes the whole subtree,
leaves first. `destroy_later` queues a subtree and `flush` destroys everything queued, which is
what a system iterating a view uses: mark inside the loop, never destroy. A type's **release hook**
(`set_release`) runs for every node about to die before its row moves, so a value that owns
something the tree cannot see gives it back.

## Clone, instancing and streaming

`clone(tree, root, parent)` deep-copies a subtree - types, every column, aspect rows, names, flags -
under a parent. A `node_reference` column pointing inside the subtree follows its target onto the
copy; one pointing outside is kept. The cross-tree overload, `clone(from, root, to, parent)`,
matches types by name and columns by name, size and kind, refuses on the first mismatch with
nothing created, and clears references to outside the subtree, since a handle of another tree
means nothing here. It is both the instancing primitive (a template tree the views never iterate,
cloned into the live one) and the streaming one (a chunk a worker built in a tree of its own,
cloned in at a frame boundary - the only shape that keeps the single-writer rule).

A clone copies a row's bytes, so a value that owns something - a buffer, a sound, a handle of
another system - would be owned twice, and given back twice by its release hook. A type says what a
copy holds with `set_clone(builder, hook, user_data)`: the hook is called for every copied node of
the type once the whole copy stands - linked, its unique names offered, its references remapped - in
the copy's pre-order, with the copy's columns holding the source's bytes, and it replaces what must
not be shared; it changes no structure. **`clone` refuses a subtree holding a node of a type with a
release hook and no clone hook** (`set_error`, nothing created): a type that gives something back
when a node dies says what a copy of that node holds, with a hook that does nothing when nothing is
the answer.

`clone(from, root, to, parent, options)` takes a `clone_match_t`. `exact` is the rule above;
`by_name` is a reload into a schema that changed: a type is still found by name or the clone is
refused, a column is carried when its name, size and kind agree and takes the destination's default
otherwise, and an aspect the same by name. `options.report` counts, a node, the columns and aspects
that were dropped and those that took their default. The map between two types is worked out once a
type the subtree holds, whatever the subtree's size; a clone in one tree makes none. A clone's cost
follows its subtree and never the number of types the trees register: the destination finds a type
by its name's hash, as `find_type` does.

A loaded scene is a subtree and its root is the tag: instancing is `clone` under a parent with the
root's transform as the placement, unloading is `destroy_subtree` on the root, and "which scene is
this node from" is `scope_of`. No group masks, no membership tags. Cross-cutting sets - a wave's
enemies, everything a quest spawned - are a column: an aspect with a mask, on the types that need
one.

## Names, scopes and paths

Names are interned per tree: `interned(tree, "x")` is the one pointer every node named `x` carries,
so a walk compares pointers. A name lives while a node carries it: the last carrier's rename,
destroy or `clear` gives it back - its bytes freed, its id the next name's - so names made at run
time do not pile up, and the pointer a name comes back with may differ. `intern(tree, "x")` keeps
one for the tree's life, and is what an app keeps: the pointer `name()` answers for every node that
carries it. A **scope** (`set_scope`) is what a loaded scene's root is; a
**unique** name (`set_unique`) is unique within the nearest scope at or above it, first registrant
keeps it, and a loser is demoted rather than refused - a rename never fails because of a lookup
table. The map behind it is kept by the mutations themselves.

A unique name is a claim on a scope, so the modelling decision is made once, on the template: a
prefab whose names are unique *inside* it flags its root as a scope, and every instance is then a
scope of its own that collides with nothing (Godot's rule for a `%` name in an instanced scene); a
unique name on the prefab's root is a claim on the scope the instance lands in - "there is one of
these here" - and instancing it twice is a real conflict, which the demoted copy and the logged
error report. Things that come in numbers carry no unique flag on their root.

One path grammar, both ways. `resolve_path(tree, anchor, "Player/Rig/Camera")`: `a/b` steps into
children, `..` climbs and never past a scope, a leading `/` anchors at the scope, `%Name` is a
unique name legal only as the first segment, `#3` is a sibling index. `derive_path` is the inverse
and picks the most robust spelling: descendant-relative, then `%unique`, then `/`-rooted, then the
`..` chain, degrading a name that would read as grammar to `#index`.

## Aspects

```
nodes::aspect_builder_t pose_builder = nodes::begin_aspect(&tree, "pose", nodes::aspect_order_t::parent_first);
nodes::column_t pose = nodes::add_column(&pose_builder, "pose", sizeof(pose_t), alignof(pose_t));
nodes::aspect_t pose_aspect = nodes::end_aspect(&pose_builder);
nodes::add_aspect(&enemy_builder, pose_aspect);   // on every type that has a position

nodes::aspect_view_t rows = nodes::aspect_view(&tree, pose_aspect); // ordered first
pose_t *poses = (pose_t *)rows.columns[pose.index - 1];
for (uint32_t row = 0; row < rows.count; row++)
{
    uint32_t parent_row = rows.parents[row];             // NO_ROW at a top; always < row
    poses[row].world = parent_row == nodes::NO_ROW ? poses[row].local : poses[parent_row].world + poses[row].local;
}
// a client that recomposes only what changed keeps the tick it last read, `seen`, and asks
// nodes::tick_after(rows.ancestry_ticks[row], seen) of a row, then seen = nodes::change_tick(&tree)
```

An aspect is declared before the first `create` of a type carrying it, and a type's aspect set is
fixed at `end_type`. `aspect_field` reaches one node's row (null for a type without the aspect),
`aspect_row` says which row, `aspect_owner` goes back. The rows are compacted: a node of a type
without the aspect costs nothing. The per-node row index lives in the slot itself
(`MAXIMUM_ASPECTS_PER_NODE` of them), so a lookup stays one slot read.

The tree stamps `ancestry_ticks` for every row whose ancestor chain changed - created, attached,
detached, orphaned, cloned in - with the change tick, whatever the aspect's order; that is how a
propagation knows to recompose a reparented node, and since nothing is cleared, two propagations
over one aspect each see it.

### The order

`begin_aspect(tree, name, order)` takes an `aspect_order_t`, and `aspect_order` answers it:

| order | the rows | kept how |
| --- | --- | --- |
| `none` | in no order; `parents` and `subtree_ends` are null | a destroy swaps the last row in |
| `parent_first` | `parents[row] < row`: a row's nearest ancestor carrying the aspect is before it | kept as the tree changes, in place |
| `subtree` | pre-order: a node's row followed at once by its descendants', siblings in authored order; `subtree_ends[row]` is the row after the subtree, so skipping one is `row = subtree_ends[row]` | rebuilt by one walk of the whole tree at the next view after a change of shape |

`subtree` rows satisfy `parent_first`'s rule too, so a propagation written for one runs on the
other. Depth order - every row of one depth before any of the next - is
promised no more; `parent_first` is the promise.

**`parent_first` is kept, not rebuilt.** A create appends a row with no parent. A node given a new
parent - attach, detach, an orphaning destroy, clone's links - has its `parents` written by the walk
over its subtree the tree makes anyway, and a row whose parent's row is now after it is appended
again. A removal fills its hole so the rule holds: the last row has nothing of the aspect under it,
and it and its ancestors after the hole move up one place each, a chain that is one row long for an
entity of a few nodes made together. The upkeep since the owner last viewed or ordered the aspect -
rows moved, and the parents rewritten below a moved row - is counted, and past half the rows plus
`ORDER_REPAIR_SLACK` the aspect is **marked** (a reparent's own `parents` write is the walk's and
counts nothing, so a build that is in order stays so whatever its size): the change in hand finishes the plain way, and the next view repacks once. So
the upkeep between two views never costs much more than the repack it replaces, and a load that
reparents everything pays one repack. A marked aspect's rows are packed and each node's row is
known; nothing is claimed of `parents` or the order until the view.

**`subtree` is rebuilt.** A create appends (a new root is last in pre-order); any other change of
shape under one of its rows - an attach, a detach, a destroy, a move among siblings - marks it, and
the next view rebuilds it with one walk of every node of the tree. It is for a tree read far more
often than its shape changes - a ui, an outline, a skeleton; `parent_first` is the kind for churn.

**The joins.** `aspect_view_t::owner_types[row]` and `owner_rows[row]` are the row's node's type and
its row in that type's pool; `aspect_rows(tree, type, aspect)` is the other way, a type's rows to the
aspect's (null when the type does not carry it). They are kept by the moves themselves, never
gathered on request, so a sweep over an aspect reaches a node's own columns - and a sweep over a
type its aspect rows - at the cost of an array read, with no handle asked:

```
nodes::aspect_view_t bodies = nodes::aspect_view(&tree, body);
const enemy_t *enemies = (const enemy_t *)nodes::view(&tree, enemy).data;
for (uint32_t row = 0; row < bodies.count; row++)
{
    if (bodies.owner_types[row].index == enemy.index)
    {
        const enemy_t *one = &enemies[bodies.owner_rows[row]];
    }
}
```

`aspect_statistics(tree, aspect)` says what keeping the order has cost: `rows`, `capacity`,
`repacks`, `repairs` (removals and appends-again answered in place) and `rows_moved`.

## What a column says of itself

A column can say what it is, for tooling - an inspector, a saver - and the tree stores what it says
and acts on none of it. After `add_column`, on either builder, `add_member(builder, column, name,
offset, size, kind)` names a part of it (a column of kind `structure` is described by its members)
and `set_column_description(builder, column, description)` gives a `column_description_t`: a line
of text, a range (`minimum == maximum` is unbounded) and a `step` (0 is the tool's), the names of an
integer kind's values from 0, and `flags` - `COLUMN_HIDDEN` (an inspector leaves it out),
`COLUMN_READ_ONLY` (shown, never edited by a tool), `COLUMN_TRANSIENT` (runtime state a saver
skips) and `COLUMN_ANGLE` (a `float32` or `float64` holding radians that a tool shows
in degrees; its `minimum`, `maximum` and `step` are in degrees, as shown, so a step of 1 is a degree;
another kind ignores it). A member says the same in `add_member`'s last argument,
`add_member(builder, column, name, offset, size, kind, description)` - a member has no handle a
later setter could name, where a column is described by its own. The caller's strings are copied at
`end_type` / `end_aspect`. A member that does not lie
inside its column, one past `MAXIMUM_MEMBERS` (64 a builder), and a member or a description for a
column of another builder are `set_error` at the call and not kept.

```
column_t pose = add_column(&builder, "pose", sizeof(pose_t), alignof(pose_t), value_kind_t::structure);
column_description_t across = {"metres from the left", -10.0, 10.0, 0.25};
add_member(&builder, pose, "x", offsetof(pose_t, x), sizeof(float32_t), value_kind_t::float32, across);
column_description_t health_said = {"hit points", 0.0, 100.0, 0.5};
set_column_description(&builder, health, health_said);
```

The questions take the column alone - its owner finds the type or the aspect - as do the
one-argument forms of `column_name`, `column_size`, `column_kind` and `column_default`:
`member_count(tree, column)`, `member(tree, column, index)` (`{}` past the count),
`member_description(tree, column, index)` (`{}` past the count or for a member that said nothing) and
`column_description(tree, column)` (`{}` for a column that said nothing). A tool walks a type's
columns with `column_at(tree, type, index)` and an aspect's with `column_at(tree, aspect, index)`,
from 0, `{}` past the count. `value_kind_size(kind)`
is the bytes a kind's value reads, 0 for `raw`, `string` and `structure`: nothing checks a column's
or a member's size against its kind, so a tool reads a value as its kind only when the size holds
it, and `dump` prints a smaller one as its byte count. The two transform aspects
describe themselves: `local` a structure of position, rotation and scale whose members say their
steps - in space a tenth for the position and the scale and a degree for the rotation, in the plane a
unit for the position, a tenth for the scale and a degree for the rotation, a `COLUMN_ANGLE` - the matrices by their kind
(`matrix4`, `transform2x3`) and read-only, `state` and `moved` transient and read-only (a hand that
clears the dirty bit breaks the update). A clone matches columns by
name, size and kind alone, whatever they say of themselves.

## Clearing, trimming, counting

`clear(tree)` takes every node as `tree_free` does - release hooks first - and keeps the types, the
aspects, the capacities and the `intern`ed names; every old handle is dead, since the slots'
generations go on. `trim(tree)` gives back the room the pools, the aspects, the free list and the
name table hold past what is live - after a level is unloaded, say. The slot table is kept: a slot's
generation is what refuses its old handles.

`statistics(tree)` says what a tree holds: nodes, slots, free slots, roots, types, aspects and
names, and the bytes its arrays have room for and the bytes their live rows fill.
`type_statistics(tree, type)` and `aspect_statistics(tree, aspect)` say the same of one pool.

## Checking a tree

`validate(tree, out_problem, out_size)` checks every invariant the tree keeps and answers false at
the first broken one with its sentence: the sibling lists both ways, the child counts, the root
count, the depths, no cycle; every live slot's rows against the pools' and the aspects' back-maps
and the joins; the counts against the free list; an ordered aspect in order against the hierarchy
and its kind's rule, and `subtree_ends`; names and unique claims against their tables. It is
O(nodes) and allocates scratch: a tool's and a test's call, never a frame's.

**The lock.** `lock(tree)` / `unlock(tree)`, counted, and `locked(tree)`. A locked tree refuses
every structural change in every build - `create`, `destroy`, `destroy_subtree`, `attach` and its
forms (`attach_before`, `attach_at`, `attach_in_place`), `detach`, the moves, a clone into it,
`flush`, `clear`, `trim`, `reserve`, `apply` and a registration (`end_type`, `end_aspect`) - each
with `set_error` naming the call, and the tree as it was. Writes to columns, `destroy_later` and a
commands buffer are what a locked sweep uses. An app locks round a sweep or a `parallel_for`, so a
pointer kept across a create becomes a line in the log at the create. The first `lock` settles the
order: every marked aspect is repacked there and every upkeep count zeroed, so a locked tree owes
no repack, a view under it is whole and writes nothing, and two workers may view one aspect. A
clone's hooks run under a lock of the clone's own that settles nothing: there `order_aspect` and the
views answer a marked aspect with `set_error` and no rows.

**The owner.** A tree is written by the thread that made it: `create`, `destroy`,
`destroy_subtree`, a clone into it, `flush`, `clear`, `trim`, `reserve`, a registration, a repack,
`lock`, `unlock` and `apply` from another thread assert - `ASSERTS_ENABLED` is true in every build.
`adopt(tree)` hands the tree to the calling thread: a chunk a job built, taken by the main thread.
Readers are not asked, nor the mutable doors (`field`, `data`, `aspect_field`, `transform`), nor
the links (`attach` and its forms, `detach`, the moves), which keep the lock alone: the check, a
call for the thread's identity, measured a third of `data`'s cost and a fifth of `attach`'s. A
thread writing a tree it does not own meets the check at its first create, destroy or clone.

**What a tool shows.** `labels_version(tree)` moves on a name or a flag of any node - `set_name`,
`set_enabled`, `set_scope`, `set_unique`, `set_user_flags` - and with `structure_version` it is
what a list of the tree's nodes is kept against. `serial(tree)` is the tree's own number from a
process-wide serial, 0 for a tree not initialised and never 0 otherwise: a tree freed and made
again - a level loaded twice - may stand at the same address with the same versions, and its
serial is what tells the two apart. The ui's outline and properties
(`ui::nodes_outline`, `ui::nodes_properties`, docs/ui.md) are built on these and on
the column's questions above: the outline keeps its rows while neither moves, and the properties
write through `field` and `aspect_field`. survivors shows both over its live tree on I.

**A handle's story.** `handle_state(tree, node)` is `live`, `stale` (this tree issued it and the
node died: the slot's generation has passed it, counted from the slot's first) or `foreign` (not a
node handle, past the slots, a pending node, or a generation this slot never had); `none` for `{}`.
`describe(tree, node, out, out_size)` writes one line a log can carry and answers its length:

```
#1 "Barrel" 'spatial' at Turret/Barrel; parent "Turret"; 1 child; depth 1; rows: spatial 1, transform 1
#2 stale: died 2 generations ago; the slot now holds "Third" 'plain'
foreign: slot 900 is past the tree's 3
```

**The print.** `dump(tree, root, &out, options)` appends the subtree (`{}` the whole tree) to a
`list_t<char>` as indented lines - a name or `#slot`, the type, the flags - kept terminated past its
length. `options.columns` adds each column by its kind and members; `maximum_depth` and
`maximum_nodes` bound it, and a line says where it cut.

## The transform aspect

`transform_aspect(tree)` registers, once, the `parent_first` aspect `"transform"` with `local`
(`transform_t`: position, rotation, scale - `transform_identity()` is the default, not zeros),
`local_matrix`, `world_matrix` (`matrix4_t`, left-handed, column-major, depth 0..1) and a state
byte. `add_transform(builder)` puts it on a type; `add_static_transform` bakes the local once after
create so a mutation after the first update has no effect (`set_static` is the per-node form).
`transform(tree, node)` marks the node to recompose; `update_transforms` sweeps the rows parents
first, recomposing a node whose local changed or whose ancestry tick is after its last reading and
every node under one that moved, and lists the movers (`changed_transforms`, `transform_changed`).
It returns at once when nothing changed: it keeps the `local` and `state` columns' versions, the
aspect's `rows_version` and the tick it last read, and with all four the same it clears the last
update's marks and does nothing else. A bulk writer of the locals goes through
`transform_view(tree)` - the aspect's rows typed: `locals`, `local_matrices`, `world_matrices`,
`states`, `moved`, `handles`, `parents`, `count` and the `local` column - and the whole rule is
this: it sets `TRANSFORM_DIRTY` in `states[row]` for each row it writes and ends with
`touch(tree, view.local)`. A write without both is not seen by the update.
The sweep composes a local with `matrix4_compose` and a world with `matrix4_multiply_affine` -
the TRS written out and the product of two affine matrices, a fifth of the general path's work.
A node without the aspect between two that have it is transparent.

`world_transform(tree, node, &out)` is the pose up the chain now, whatever the cache says, and
`set_world_transform(tree, node, world)` writes the local that gives a world pose; `world_pose` is
the position and rotation alone. A position goes through each ancestor's scale, rotation and
translation exactly; rotations compose as the quaternion product and scales multiply. Under an
ancestor that is rotated and scaled unevenly the true basis shears, which a TRS cannot hold: there
these are the standard answer and the world matrix is the exact one. A scale of 0 on any axis above
the node refuses the set - false, `set_error`, nothing written. `attach_in_place(tree, child,
parent)` is `attach` with the child's world transform kept (plain `attach` for a node with none,
and `{}` detaches in place); under a parent with a scale of 0 at or above it the whole is refused.

### The transform in the plane

`transform2_aspect(tree)` is the same client on the same rules - `parent_first`, the dirty bit, the
change tick, the idle return - over the shapes module's 2 x 3 affine: the aspect `"transform2"` with
`local` (`transform2_t`: position, rotation in radians, scale; `transform2_identity()` the default),
`local_matrix` and `world_matrix` (`shapes::transform_t`), `state` and `moved`. `add_transform2`,
`transform2` / `transform2_const`, `world_matrix2` (its `e`, `f` the world position),
`update_transforms2`, `transform2_changed` and `changed_transforms2` mirror the space's doors. A
node carries one or the other or both, and neither reads the other. There is no static form and no
world setter in the plane until something asks. `survivors` poses its ground, its orbit and its
blades with it, and writes only the sprites of what moved.

## Threads

Single writer. Views and columns may be read from workers while nothing mutates - `parallel_for`
over a view is the intended hot path - and every mutation is the owner's. Pointers from `view`,
`column_data`, `field` and `aspect_view` are valid until the next structural change (create,
destroy, clone, attach, detach, a move among siblings) - `rows_version` says which. `aspect_view`
and `order_aspect` are the owner's calls: a marked aspect is repacked there, and the upkeep count
zeroed, so the owner views - or locks, which settles every aspect - before the workers read, and a
worker asking `aspect_view` for itself finds the order settled and writes nothing. The names
`type_name`, `type_description`, `column_name` and `aspect_name` hand back live until the next
`end_type` or `end_aspect`.

A release hook, and a callback of `visit` or `each`, may create nodes - the tree reads again
whatever a create moves - and destroys through `destroy_later`. A node a callback destroys outright
is skipped where it was, with its children re-homed as roots rather than walked; a row `each`'s
callback adds is not walked.

A worker that wants a tree changed records the change into a commands buffer, below, and the owner
applies it.

## Commands a worker fills

A `commands_t` is a tree's changes recorded where the tree may not be written - a job, or a sweep
over a view - and applied later by the tree's writer. Recording reads no tree, so a job fills its own
buffer beside any number of readers; one thread fills a buffer at a time, and its allocator must
outlive the job (a worker's `allocator_temporary()` is rewound after it). It is not
`graphics::commands_t`, the GPU's command buffer, another thing in the namespace beside it: code
with both namespaces open writes `nodes::commands_t` and `graphics::commands_t`.

```
commands_t spawns;
commands_init(&spawns, allocator);
node_t bullet = create(&spawns, types.bullet);          // a pending node
set_field(&spawns, bullet, types.bullet_column, &value, sizeof(value));
attach(&spawns, bullet, arena);
...
apply(&tree, &spawns);                                  // by the owner, once the sweeps are over
node_t made = resolved(&spawns, bullet);                // what it became
```

`create` and `clone` answer a **pending node**: a `node_t` of `handle_type_t::pending_node`, its
index the buffer's count of them and its generation the buffer's serial (the process-wide serial a
tree's seed comes from). No tree accepts one, and no other buffer: a record naming another buffer's,
or one of this buffer's from before its last apply or clear, is `set_error` and not recorded. The
buffer that made it takes it wherever a later command takes a node, so a pending parent takes
pending children. The commands mirror the tree's: `destroy` orphans the children and
`destroy_subtree` takes the subtree; `attach` needs a parent and `detach` makes a root.
`set_field` takes a type's column or an aspect's, told apart by its owner. A clone from another
tree reads that tree at the apply, so it must stand until then.

`apply` runs the commands in the order recorded and checks what a record could not: a node dead by
then skips its command silently, as `flush` skips one, and a clone of a dead root makes nothing; a
column not of the node's type or of an aspect it carries, bytes of the wrong size, or a transform on
a node without one is `set_error` and that command skipped. Afterwards the buffer is empty with a new
serial, and `resolved(&commands, pending)` answers what each pending node became - `{}` where its
create or clone made nothing - until the next record or clear. Several buffers of a frame are applied
in an order the app fixes (a job's index, not the order the jobs finished), so a run repeats.

## What it is not

A graph: links with sockets are the app's columns. A file format: saving a tree is the app's,
through `document` if it likes - the column value kinds are metadata for that and for an inspector,
and the tree reads them in exactly one place, the reference remap in `clone`.

## Config

`nodes::MAXIMUM_COLUMNS` (32, per type and per aspect), `MAXIMUM_ASPECTS_PER_NODE` (4),
`MAXIMUM_NAME_LENGTH` (64), `COLUMN_NAME_LENGTH` (32), `DEFAULTS_CAPACITY` (2048 bytes a builder
stages), `DESCRIPTION_LENGTH` (192), `ORDER_REPAIR_SLACK` (64 rows moved or rewritten a
`parent_first` aspect is allowed past half its rows before it is marked for one repack).

`MAXIMUM_ASPECTS_PER_NODE` is the app's, and four is what keeps a slot one cache line: a fifth
makes it two lines for every node of every tree, and the handle path reads both. Aspects used as
tags need no row - a tag is a set of types - and an aspect with no column is legal.
