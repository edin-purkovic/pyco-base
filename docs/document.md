# The pyco base document format

`namespace pyco::document` reads and writes pyco base's own text format: settings, scene
files, tool layouts, asset metadata, logs of records - anything a tool persists. Files use
the `.pdoc` extension by convention; an app may pick its own. The design goals, in order:

1. **Diffs are local.** One line is one fact. Adding, changing or removing a value touches
   one line; reordering records is a pure move. There are no trailing commas, closing
   brackets or indentation to keep in sync.
2. **Humans and tools share the file.** Comments survive a tool's save, and a load /
   change one value / save cycle diffs by exactly that line.
3. **Types live where values are read.** The file has numbers, identifiers and strings;
   what a `position` *is* is decided by the code that reads it, and an app's own types
   use the same machinery as pyco base's vectors.
4. **Files that never fit in memory still work.** A cursor streams one record at a time
   and can land on the next record from any byte offset.

Not JSON (no comments, no lexical types, trees diff badly), not YAML (indentation is
structure, scalars get type-guessed), not TOML (tables nest, no references).

## The format

```
# scene.pdoc - one record per thing; nesting is by reference, never by indentation
scene main
- version: 3
- ambient: 0.1, 0.1, 0.12

node light_01
- parent: root
- components: point_light, modifier   # bare words: references and names
- position: 1.0, 2.0, 0.5
- label: "Key light"                  # quoted: text, may contain , and #

mesh quad
- vertices:                           # a block: one element per row
| 0, 0, 0,  0, 0
| 1, 0, 0,  1, 0
- indices:
| 0, 1, 2,  0, 2, 3

entry "John Smith"
- jwt: "ABC.CDEFG.HJK"
- photo:
| iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNkYPhfDwAChwGA60e6kgAA
| AABJRU5ErkJggg==
```

### Every line is classified by its first character

After leading whitespace (indentation is allowed and never meaningful):

| first character | the line is                                                       |
|-----------------|-------------------------------------------------------------------|
| `#`             | a comment                                                         |
| `-`             | an attribute: `- key: value`                                      |
| `\|`            | a row of the preceding attribute's block, verbatim after the `\| ` |
| nothing         | blank                                                             |
| anything else   | a record header: `type` or `type name`                            |

Every line parses on its own, so the parser is a single pass with no modes, and every
error carries `path:line:column`.

- **Header.** `type` is an identifier; `name` is an identifier or a string, and optional.
  An end-of-line comment is allowed. The record runs until the next header. Duplicates
  (two records with the same type and name) are kept in order; uniqueness is the app's rule.
- **Attribute.** `key` is an identifier; `:` is required. The value is tokens separated
  by commas, may be empty, and ends at a `#` outside strings. A trailing comma is fine;
  an empty element (`1,, 2`) is an error. An attribute before the first header is an
  error. A repeated key is another attribute, kept in order.
- **Block.** The `|` lines *directly* following an attribute whose inline value is empty
  are its rows. The `|` and one following space are stripped; the rest is verbatim, so
  shader source, base64 and text with `#` in it need no escaping. Any other line - blank,
  comment, attribute, header - ends the block, and a `|` line that does not directly
  follow an attribute or a row is an error. An attribute has an inline value or rows,
  never both.
- **Tokens.** Three kinds; there is no schema and no reserved word:
  - number: `[-+]?digits[.digits][e[-+]digits]`, `0x` hexadecimal, `inf`, `-inf`, `nan`
  - identifier: `[A-Za-z_][A-Za-z0-9_]*` - references, enum names, `true` / `false`
  - string: `"..."` with the escapes `\"` `\\` `\n` `\r` `\t` - every text value, so paths,
    URLs and tokens are quoted
- **Encoding.** UTF-8; a leading BOM is skipped. LF or CRLF - the document remembers which
  and writes it back, and it also remembers a missing final newline.

### Arrays need no syntax

A value *is* a sequence of tokens, a scalar is a sequence of one, a block is a sequence
of rows. Commas separate tokens on a line, line breaks separate rows, and the reader
decides what a token or a row means. Four forms, all one element per line beyond the
first, so inserting in the middle is a one-line diff:

| form           | use it for                                         | example                              |
|----------------|----------------------------------------------------|--------------------------------------|
| inline list    | a few scalars or references                        | `- children: light_01, light_02`     |
| block          | a table: vertices, indices, a matrix as four rows  | `- vertices:` then `\| 0, 0, 0, 0, 0` |
| repeated key   | small structs that want a label                    | `- texture: albedo, "wood.png", 2, 2` |
| records        | elements with identity, referenced from elsewhere  | `- parent: group_01`                 |

Two levels come for free (a block of rows of tokens); anything deeper is a record per
element, the same rule as for nesting.

## Reading

`document_t` is the DOM: `parse` / `load` build it from text or a file, `write` / `save`
produce text or a file. **`save` is a save** (`filesystem`'s `replace`): the file holds the whole old
document or the whole new one at every moment - a full disk or a crash midway leaves the old one, where it used to
leave half a theme or a settings file - and keeps what it is, its links, mode and other names. So do `schema_save`,
`theme_save`, `styles_save` and `sheet_save`, which go through it. `append` is not a save: it writes at the end of a
file the caller opened. Records are found by type and name, or walked by type in file
order; attributes by key, with `find_next` for repeated keys.

```cpp
document::document_t scene = {};
if (!document::load(allocator, "scene.pdoc", &scene)) { log_error("%s", error()); }
document::record_t *light = document::find(&scene, string("node"), string("light_01"));
vector3_t position = {};
document::read_vector3(*light, string("position"), &position);   // untouched when missing or malformed
for (document::record_t *node = document::find_next(&scene, string("node"), nullptr); node; node = document::find_next(&scene, string("node"), node)) { ... }
document::destroy(&scene);
```

### Readers are cursors

Every value is read through a `reader_t`, a cursor over one value's text. Each `read_*`
consumes one token, converts it and skips the comma after it; `read_end` insists nothing
is left; `peek` looks ahead; `at_end` is `peek() == end`. The first failure latches:
`error()` gets `path:line:column: 'key' expects a number, got identifier x`, later calls
return false without touching their outputs, so a reader chains calls and checks once.
Copying a reader is a checkpoint. A missing key gives a failed reader with `missing` set
and `error()` untouched - a lookup miss, like `find` returning null - so
`vector3_t position = {}; read_vector3(record, key, &position);` is the
optional-with-default idiom and stays quiet.

### A parse that is told rather than logged

`set_error` logs, which is right for a file an app asked to load: a theme, a sheet, a schema that
does not parse is the app's failure, and `load`, `schema_load` and the ui's loaders keep that form.
A text being typed is another thing - wrong most of the time, and that is the parse's answer, not a
failure of the program - so `parse` takes a `failure_t` as its last parameter. Handed one, it
writes the failure there - the line and the column (1-based, a byte), the line's offset, and the
message alone, bounded as `error()` is - in place of `set_error`, and leaves `error()` as it was.
The `.pdoc` editor provider parses that way at every pause.

```cpp
document::failure_t failure;
if (!document::parse(allocator, text, length, &parsed, "document", &failure))
{
    // failure.line, failure.column, failure.message - nothing in the log, error() untouched
}
```

**Only a text's own failure is a broken file**. `failure_t::cause` says why a parse or a load
failed: `text` - the text does not read, at its line and column; `refused` - a room was refused, the file's read, the
cursor's or the copies into the document; `unread` - the file could not be read: not opened (locked, its permission
refused, SDL's own room), its size unknown, or a short read. `load` takes a `failure_t` too, so an app that sets aside
a file that does not read sets aside only that: on `refused` or `unread` the file is as sound as it was, and is left
and tried again later.

```cpp
document::failure_t failure;
if (!document::load(allocator, path, &record, &failure))
{
    if (failure.cause == document::failure_cause_t::text)
    {
        // it truly does not read: set it aside
    }
    else
    {
        // refused or unread: the file is as it was - leave it, say so, try again in a moment
    }
}
```

A file that could not be read is said by the read, as every filesystem door says it, and its words are in the failure
too.

Three ways to open a reader on an attribute:

- `read(record, key)` / `read(entry)` - the whole value: the inline tokens, or every row
  of a block with line breaks separating like commas. Layout-independent: the same loop
  reads `- points: 0,0,0, 1,0,0` and the block with one point per row.
- `read_line(entry, row)` - one row, when rows *are* the structure: a row with four
  numbers instead of five is reported on that row.
- `read_bytes` / `read_block_text` - the rows joined back into one value, never lexed:
  base64 (an inline string when short) and multi-line text.

A `#` outside a string ends the tokens of a row read this way; `read_bytes` and
`read_block_text` see rows verbatim.

### Custom types

pyco base's math types are the reference implementation of a two-level pattern, inline in
the header: the reader level consumes tokens and composes, the record level adds `read`
and `read_end`. An app's type is the same code:

```cpp
struct vertex_t { vector3_t position; vector2_t texcoord; };

bool read_vertex(document::reader_t *reader, vertex_t *vertex)
{
    vertex_t result;
    if (!document::read_vector3(reader, &result.position) || !document::read_vector2(reader, &result.texcoord)) { return false; }
    *vertex = result;
    return true;
}

bool read_vertices(const document::record_t &record, list_t<vertex_t> *vertices)
{
    const document::entry_t *attribute = document::find(record, string("vertices"));
    if (!attribute) { return false; }
    for (uint32_t row = 0; row < document::line_count(*attribute); row++)
    {
        document::reader_t reader = document::read_line(*attribute, row);
        vertex_t vertex;
        if (!read_vertex(&reader, &vertex) || !document::read_end(&reader)) { return false; } // "mesh.pdoc:5:12: 'vertices' expects a number, got the end of the value"
        list_push(vertices, vertex);
    }
    return true;
}
```

An inline list of unknown length is `while (!at_end(&reader))`. A reader that accepts
alternatives (`color: red` or four numbers) branches on `peek`. `read_enum` maps an
identifier to its index in a names table for any `enum class`. Numbers are strict: the
integer readers reject `1.5` and `1e3` and check the range; `read_float32` rejects values
outside float32 range; `read_bool` takes only the identifiers `true` / `false`;
`read_text` takes only a string (unescaped into the allocator you pass, 0-terminated).

## Writing

`writer_t` is the mirror image: `write(record, key)` targets an attribute - replacing
the first one with that key in place, keeping its position and end-of-line comment - or
`append(record, key)` adds another one (repeated keys), and `insert(record, index, key)`
adds one at `index` among the record's entries, comments and blank lines counted (0 to
their count, which appends), so an app whose attributes are in an order of its own can put
one back where it was; `write_*` append tokens with `, `
between them; `write_line` ends a row and the first call makes the value a block;
`write_end` commits. Tokens after the last `write_line` become a final row. **An attribute
is written whole or not at all**: what the writer builds is its own until
`write_end`, which has every room in the record's allocator - the rows, their texts, the
value, and for a new attribute its struct, key and place - before it replaces or adds the
attribute. A refused one answers false, said, and the record is as it was: the old value
is kept, where the writer used to clear it when it began. The record-level `write_*`
answer the same. A cursor that meets a refused room fails as for a bad line -
`next` false, `failed`, said - and never keeps a record short of a line or a row.
`write_bytes` / `write_block_text` do the base64 and multi-line text forms;
`write_vector3` and friends are two-line functions over `write_float32`, and so is an
app's `write_vertex`.

Numbers are written as the shortest text that reads back to the same value (`0.1` stays
`0.1`), strings are always quoted, so every value has exactly one spelling. Only
attributes touched by a writer are reformatted; every other line - comments, blank lines,
the original spacing of untouched values - is written back exactly as it was read, which
is what makes a tool's save a one-line diff of a hand-edited file.

Records and entries are nodes in the document's arena and the lists hold pointers, so a
`record_t *` or `entry_t *` stays valid across `add`, `insert`, `append` and `remove` until
`destroy`. `add` appends a record; `insert` puts one at an index, so an app whose file is in
an order of its own - a construction, each record using those before it - can put a record
back where it was. Edits allocate from the arena and replaced values are reclaimed by `destroy`
only; an editor that rewrites the same values thousands of times between saves should
`write` + `parse` to compact, or `init` afresh (`init` releases a live document first).
The `source` field of a record, entry or row is the original line; the writer emits it
verbatim when set, so clear it after changing fields by hand.

## Streaming: files that never fit in memory

`cursor_t` reads one record at a time, from a file in `CHUNK_SIZE` (1 MB) chunks or from
memory. A file may be any size; **one line** is held as a `string_t`, so a line past 2^32 - 2 bytes is a
failure of the file, never a length that wraps (the carry across chunks summed it in 32 bits). Memory is one chunk plus one record whatever the file size; a streamed record and
everything it points to live until the next `next()` or `close()`, so anything kept is
copied (the same rule as the temporary allocator).

```cpp
document::cursor_t cursor = {};
document::open(allocator, "sensors.pdoc", &cursor);
document::record_t *record = nullptr;
while (document::next(&cursor, &record)) { ... }        // false at the end, or on an error: cursor.failed + error()
document::close(&cursor);
```

- **The record is the unit of memory.** A record must fit, so record granularity is your
  chunk size: an hour of samples as a block per sensor, one parcel's calibration per
  record - not a sample per record, and not a year in one block. There is deliberately no
  streaming inside a record.
- **Resync from any byte.** `seek(cursor, offset)` lands on the first record header at or
  after the offset: a line cut by the offset is discarded, a line that starts exactly there
  is kept (the byte before decides), then comments, attributes, rows and blanks are skipped
  up to a header. That is a property of the grammar - a nested format cannot do it without
  the parse stack from byte 0 - and it is what makes indexes and parallel splits possible.
  Line numbers are unknown (0) after a seek past 0; `record.offset` is always exact.
- **Finding a record.** `locate(cursor, type, name, &offset)` scans forward for the header
  at disk speed without lexing anything else, and leaves the cursor on that record; false
  is a lookup miss (`cursor.failed` tells an error apart). Fine for a one-off. A tool that
  looks things up builds an index in one cursor pass (`type name -> record.offset`, itself
  a `.pdoc` loaded into a `map_t`, validated by the source's size and a hash of its first
  and last MB, appended for append-only logs) and `seek`s. Best of all is sharding by the
  thing looked up (`parcels/parcel_0007.pdoc`, `logs/2026-08-30/sensor_07.pdoc`): the
  directory is the index, appends are per file, and `filesystem::glob` and the watcher
  already exist.
- **The whole file on every core.** Split the size into N byte ranges and give each
  `jobs::parallel_for` index a cursor: `seek` to the range's start, `next` until a record
  whose `offset` is at or past the range's end. Every record is visited exactly once,
  memory is one chunk per worker, and the run is disk-bound (the `document` example shows
  this at 7-9x on 13 workers).
- **Writing a stream.** `append(file, record)` writes one record's lines to an open
  `filesystem::file_t` - the streaming write side and the shape of an append-only log. A
  filter tool is `next` / modify / `append` in constant memory; a streamed record can be
  written to with the normal writers.

`parse` is itself a cursor consumer (it copies each record into the arena), so the DOM
and the stream share one parser, one lexer and one set of error messages.

## Numbers and locales

The format always uses `.` as the decimal point. Conversions go through the C-locale
`_l` functions (`strtod_l`, `strtof_l`, `snprintf_l` and their glibc / Windows equivalents), so a
process that called `setlocale` still reads and writes the same bytes - and, since the
global-locale `strtod` and `localeconv` take a lock on Apple, readers scale across
threads. Numbers are read by core's `string_to_float64` / `string_to_float32` - Eisel-Lemire on a
decimal's first 19 significant digits, the C-locale strtod for what those do not decide - to the
nearest value whatever the thread's rounding mode. `read_float32` reads its float from the text
once, never as a double rounded again, which is wrong at a float's midpoint. Float text is core's round-trip text
(`float64_to_round_trip_string` / `float32_to_round_trip_string`, which JSON writes too): the shortest
correctly rounded decimal - the shortest that reads back to the value through the reader of its own
type, the nearest when two are that short - laid out as `%g` lays it out at its digit count, at least
15 for a float64 and 6 for a float32. That is the text of the formatter before it - the fewest of
`%.15g` to `%.17g` (`%.6g` to `%.9g`) that read back - but at 46 float64 and 3 float32 powers of
two, where the interval below a value is half the one above and the old text carried a digit more
than it needed; the value never moved.

## Schemas

A schema says what a document may contain: record types, their fields, each field's kind,
default and flags. It is a consumer of the DOM - nothing in the format changes - and it
closes the one silent failure the format has on its own: a misspelled key. `validate`
lists every problem with a line, so an editor can show them all at once.

One `schema_t`, two front ends. From code:

```cpp
document::schema_t schema = {};
document::schema_init(allocator, &schema);
document::schema_type_t *node = document::schema_add_type(&schema, {.name = "node", .base = "entity"});
document::schema_add_field(node, {.key = "parent", .kind = document::field_kind_t::reference, .optional = true, .reference_type = "entity"});
document::schema_add_field(node, {.key = "position", .kind = document::field_kind_t::vector3, .default_value = "0, 0, 0"});
document::schema_add_field(node, {.key = "mode", .kind = document::field_kind_t::enumeration, .default_value = "dynamic", .names = MODES, .name_count = 3});
```

and the same schema as a file - a field is a record, the format's own rule applied to
itself, so a default is an ordinary attribute read by the field's kind:

```
type node
- base: entity
field parent
- type: node
- kind: reference
- optional: true
- reference: entity
field position
- type: node
- kind: vector3
- default: 0, 0, 0
field mode
- type: node
- kind: enumeration
- default: dynamic
- names: static, dynamic, kinematic
```

`schema_load` / `schema_parse` read the twin (types, then bases, then fields, so order in
the file does not matter), `schema_save` / `schema_write` produce it in that canonical
form, and a schema file is itself validated against a built-in schema of schemas first,
so a typo in a schema gets the same `path:line` message as a typo in a scene.

- **Kinds**: every reader kind (`boolean` .. `matrix4`, `text`, `bytes`, `identifier`),
  `reference` (an identifier naming a record whose type is the given one or derives from
  it), `enumeration` (one of `names`), `any` (only that the value lexes).
- **Flags**: `optional`, `list` (any number of values, inline or as rows), `repeated` (the
  key may appear more than once), a `default` in value text, checked against the kind when
  the field is added. Absent, no default, not optional: a missing-field problem.
- **Types**: `base` (fields are inherited; `schema_find_field` walks the chain, and a
  reference to a base type accepts a derived record), a name rule (`optional`, `required`,
  `none`; not inherited), `allow_unknown` (extra keys are fine on the type and everything
  deriving from it); `allow_unknown_types` on the schema.
- **`validate(document, schema, &problems)`** appends every problem in file order: an
  unknown record type, a name rule broken, an unknown key (with "did you mean" within two
  edits), a key repeated that may not be, a value that does not read as its kind (the
  readers' own messages, column included), a reference to a record that does not exist, a
  missing field. **It says nothing to the log**: its problems are its report, so the reads it
  makes report into its own record rather than through `set_error` - a caller that wants a
  line in the log writes one, as the schema and theme loaders do with the first problem.
  `problem_t` carries what and where for a tool - `kind`, the `record` and
  `entry` nodes (stable, so they are also the handles for fixing), the schema `field`
  concerned (the suggestion for an unknown key, the one missing, the one whose value
  failed) - and for people a line, a column, and a message. **Where a value's read stopped,
  the line and the column are that place** - a list's later row, perhaps, not the key's line -
  and the column is 0 for every other problem, whose line is the entry's or the record's.
  **The message is the words alone** ("unknown key 'positon' (did you mean 'position'?)"),
  made at their length on the problems' allocator, so `free_problems(allocator, &problems)`
  pairs every `validate` as `free_entries` pairs `filesystem::list`; `problem_format(problem,
  buffer, size)` writes the line with its place in front - "scene.pdoc:14: node light_01:
  unknown key ..." or, where a read stopped at a column, "path:line:column: type name: words" -
  which is what the schema and theme loaders hand to `set_error` (a message that
  carried its path first lost its words to a long one). A fix-it pass is a loop over
  the list: `rename(record, entry, problem.field->key)` for an unknown key with a
  suggestion, a writer for a missing field, `remove` for the rest. Reader failures inside
  `validate` are logged as they are found, like any reader failure.
- **`read(schema, record, key)`** reads the value, or the field's default when the key is
  absent (`missing` set, not `failed`), so app code reads defaults through the same
  `read_vector3`.

Not built, by design: generated structs and `read_node` / `write_node` from the same
schema - the schema is shaped so a generator can read the same file when there are more
record types than anyone wants to hand-write readers for.

## Editor support

`document::editor_provider(&provider, schema, allocator = nullptr)` fills in a `document::editor_provider_t`, whose
`provider` is the format's own `text::language_provider_t` (see "Providers" in `docs/text.md`):
`ui::set_code_provider(&document,
&provider.provider)` on a `.pdoc` a person is editing and the editor shows what this module knows
about it - the format's parse error where the parse stopped, every `document::validate` problem
under the key it is about with the schema's own name for it as the diagnostic's `code`, and one
fold range per record, which is the format's only block. `hover` says what the schema says a
field is - its kind, whether it is a list or repeats, and the default a missing key would read as,
which is the one thing about a `.pdoc` a person cannot see by looking at it - and `completions`
offers the record type's fields on an attribute line and the schema's record types on a line that
opens one, which are the format's only two places a name can go. It is **synchronous**: a `.pdoc` a person
edits by hand parses in microseconds, so the answer is published inside `analyse` at the version
it was handed - the case the seam is cheapest in, because every answer is then placed against the
buffer with nothing to map. The schema is the caller's and may be null (parse errors only);
`free_editor_provider` releases what was kept for every document it was asked about. The Code
editor entry of `examples/design_system` is it, over a schema built in code.

`tools/vscode-pdoc/` is a VS Code extension with a TextMate grammar for `.pdoc` (headers,
keys, numbers, identifiers, strings and escapes, rows, comments). Link it into
`~/.vscode/extensions/` and reload; the grammar file works in any TextMate-based editor.

## What is deliberately not there

Indentation nesting, dotted keys (`window.size` is a `settings window` record), a schema,
reserved words, a format-version line (apps version their data: `- version: 3`), streaming
inside a record, memory-mapped files (`seek` + chunked reads are as fast through the page
cache; a `filesystem::map` could sit behind the same `open` if random access ever profiles
as the bottleneck), a binary twin (the DOM is the interface and the text is one reader /
writer, so one could be added without touching anything that reads records).
