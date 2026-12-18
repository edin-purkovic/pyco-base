# JSON

`pyco_json.h` and `libpyco-json.a`, `namespace pyco::json`: JSON for talking to other
programs. Language servers speak it framed by a `Content-Length` header (LSP); agents and tools
speak it one message per line over stdio (ACP, MCP, Claude's `stream-json`); glTF is written in
it. pyco base's own data stays `.pdoc` (`docs/document.md`) - JSON is for programs pyco base does
not control, so it lives outside `pyco_base.h`, in an archive an app links only when it talks to
one:

```cmake
target_link_libraries(my_app PRIVATE pyco-json)   # brings pyco-base with it
```

The core never reaches it: `pyco-json` links `pyco-base`, never the other way round, and
`pyco-link-tests`' guard (`tests/link/check.cmake`) fails a build whose core archive carries a
symbol of `pyco::json`.

**Here: opening a message and the cursor that reads it, the writer, and the framer that cuts a
stream into messages and frames them going out**, swept over JSONTestSuite and a seeded fuzz.

## One complete message at a time

Every consumer above can find a message's end without parsing JSON: a raw newline cannot occur
inside JSON text (RFC 8259 section 7 requires control characters in strings to be escaped), so a
line is a message, and LSP's header gives the length. So nothing is parsed before the last byte of
its message has arrived, and nothing needs a reader that resumes in the middle of a token - a
reader that could would cost every string view (a string may straddle two reads) and every token
its restart, and save no memory, since the message is held whole either way. **The message is the
unit of memory**, as the record is the `.pdoc`'s.

## Opening: validated whole, then pulled

```cpp
json::message_t message = {};
if (!json::open_text(allocator, text, length, &message))
{
    // message.failure.offset, .line, .column, .message - nothing in the log
}
json::cursor_t root = json::root(&message);
...
json::close(&message);
```

`open_text` makes one pass over every byte - the grammar, every escape, UTF-8, the depth, nothing
but white space after the value - and a message that fails it is refused **whole**, before the app
has acted on any part of it. A reader that validates only what it reads (simdjson's On-Demand) can
hand an app half of a message whose end is garbage; this one cannot. After the pass a read fails
only when the value is not what the caller asked for.

`text` is the caller's and must outlive the message: strings are views into it. `open(allocator,
path, &message)` reads a file whole and owns its bytes. A live message is closed before it is
opened again; `close` twice, or on `= {}`, is nothing.

**Failures are the message's own record**, never `set_error`: a peer that sends garbage is the
app's to judge and to log (an LSP client has its own output channel), and must not flood pyco base's
log. The record is the first failure's - the open pass's refusal, or the first read that found a
value other than the one it asked for - with its byte, line and column (1-based, the column a byte).
A file that cannot be read is filesystem's failure and says so in the log as every read does; its
words are copied into the record too.

## The cursor

The `.pdoc` reader's idiom: **the first failure latches** - the cursor that failed stays failed,
later reads return false and leave their outputs alone, so a caller chains reads and checks once.
**A cursor is a position, so copying one is a checkpoint**: a few words - the message, the offset,
the depth and a bit per level - and no buffer. Keys arrive in any order (nothing in JSON-RPC puts
"method" before "params"), and a copy taken where an object begins finds each of them without a
tree:

```cpp
json::cursor_t object = json::root(&message);
json::read_object(&object);

json::cursor_t at = object;
string_t method = {};
json::find(&at, string("method")) && json::read_string(&at, &method);

at = object;
int64_t id = 0;                      // stays 0 when "id" is missing
json::find(&at, string("id")) && json::read_int64(&at, &id);

at = object;
uint32_t line = 0, character = 0;
if (json::find(&at, string("params")) && json::read_object(&at) && json::find(&at, string("position")) && json::read_object(&at))
{
    json::cursor_t position = at;
    json::find(&at, string("line")) && json::read_uint32(&at, &line);
    json::find(&position, string("character")) && json::read_uint32(&position, &character);
}
```

**A value is ahead or none is.** The root is ahead at first; `next_key`, `next_element` and a
`find` that succeeds stop the cursor on a value; a read takes it. Inside a container between its
members nothing is ahead, and `peek` says `none`.

- `read_object` / `read_array` enter the container ahead. `next_key(&cursor, &key)` and
  `next_element(&cursor)` step to the next member or element, and return false at the container's
  end, which they pass, stepping out - false with `failed` clear is the end, not a failure. A value
  the caller did not read is passed by the next step, so a walk reads only what it wants:

  ```cpp
  json::read_object(&cursor);
  string_t key = {};
  while (json::next_key(&cursor, &key))
  {
      if (string_equals(key, string("type"))) { json::read_enum(&cursor, TYPES, TYPE_COUNT, &type); }
      // every other member passed, containers and all
  }
  ```

- `find(&cursor, key)` searches the object the cursor is in, **from the cursor to the object's
  end**, and stops the cursor on the value. A key that is not there is a **lookup miss**: the
  cursor latches with `missing` set and nothing is recorded, so `int32_t size = 12;
  json::find(&at, key) && json::read_int32(&at, &size);` keeps the default.
- `leave` passes the rest of the container the cursor is in and steps out; `skip` passes the value
  ahead; `read_raw` hands back the value ahead's exact bytes, for a caller who passes it on unread
  (an MCP tool's `inputSchema`).
- `peek` names the kind of the value ahead: `object`, `array`, `string`, `number`, `boolean`,
  `null`, or `none`.

Asked in the wrong place - `next_key` outside an object, a read with nothing ahead - a call fails
and says so; it never reads past the message. `cursor_t = {}` and a cursor on a message that never
opened read nothing.

## A key twice

RFC 8259 says the names in an object SHOULD be unique, not MUST; JSONTestSuite marks an object with a
key twice as one every parser must accept. Parsers disagree about it - the first copy, the last,
both - and that disagreement between two programs reading one message is how a check made by one
is passed by the other (the Minefield's section 5 records a CouchDB remote code execution from
exactly this). So:

- the message **opens**, and `next_key` hands both copies to the app, in order;
- **`find` refuses**: it looks at every member from the cursor to the object's end, not only up to
  the first match, and a second copy - spelled the same or escaped differently - fails with "the key
  "a" is in the object twice: find chooses neither". No set, no memory: the scan to the end is the
  cost.

## Strings

`read_string` hands back a **view into the message** when nothing in the string is escaped, and the
string **decoded into the message's arena** when something is; either lives until `close`. A decoded
one is 0-terminated. `read_text(&cursor, allocator, &value)` copies into the caller's allocator,
0-terminated, at exact size (`free(allocator, value.data, value.length + 1)`). Keys are strings: a
decoded key is found by what it decodes to.

Every RFC 8259 escape is read - `\" \\ \/ \b \f \n \r \t \uXXXX` - and a surrogate pair becomes one
code point. Nothing else after a backslash opens.

**A lone surrogate, and bytes that are not UTF-8, read as U+FFFD**, and `message.replaced` says the
message held one. A lone surrogate is an escape `\ud800` with no partner - valid JSON text that is
not a character. JavaScript writes one wherever a string was cut between the halves of a pair (a
truncated tool result, a `.slice`), and most of the programs an editor talks to are JavaScript;
refusing would throw away a whole event over one character. WTF-8 - keeping the surrogate's bytes -
would put text that is not UTF-8 into a `string_t`, and every string pyco base hands on is UTF-8:
`text::decode` would turn it into three U+FFFD later. Raw bytes that are not UTF-8 get the same rule,
one for "not Unicode". `options.strict` refuses both instead, as I-JSON (RFC 7493 section 2.1) does;
`read_raw` keeps the exact bytes for a caller who must return them to the program that sent them.
What is UTF-8 is told by core's `text::decode`: an overlong form, an encoded surrogate, a value past
U+10FFFF and a truncated or stray byte are each one replaced byte. The open pass asks it of a string as
one run - `text::utf8_valid_end` over the bytes up to its closing quote - and only of a string that
holds a byte past ASCII; a failure found inside a string checks the bytes before it first, so the
failure reported is the first in the message, as a byte-at-a-time pass would find it. A read leans
on that pass: finding a string's end, comparing a key and decoding stop only at a quote or a
backslash - a control character cannot be in a passed string, and a byte past ASCII is UTF-8 unless
`message.replaced` says something was replaced, in which message alone a string's bytes past ASCII
are checked again, as one run.

A raw control character in a string is refused at open: RFC 8259 escapes them.

## Numbers

- **Integers** - `read_int32`, `read_uint32`, `read_int64`, `read_uint64` - are exact and
  range-checked from the digits, never through a double, and take integer syntax only: `1.5`, `1e3`
  and `1.0` are refused, as the `.pdoc` reader refuses them. `-0` is 0.
- **`read_float64`** is correctly rounded through core's one conversion, `string_to_float64`, and
  **`read_float32`** through its own, `string_to_float32` - read once, never a double rounded again,
  which is wrong at a float's midpoint. A number past the type's largest finite value is refused
  (`1e400` as a float64, `1e39` as a float32): I-JSON's numbers are finite, and JSON has no text to
  write an infinity back as. One under the smallest reads as 0. A number's text has no length bound
  (a hundred digits is valid JSON): a long one is converted from a copy in the message's arena.
- Big integers past 64 bits are refused by the integer reads and read by `read_float64` as the
  nearest double; `read_raw` hands back the digits.

## The writer

The mirror of the cursor: tokens in, into a growing buffer of the writer's own, with the
punctuation its own - a comma before every member and element after the first, a colon after every
key - so a message it finishes is JSON, and the reader here opens it.

```cpp
json::writer_t writer = {};
json::init(allocator, &writer);                  // writer_options_t{.indent = 2} for a file
json::begin_object(&writer);
json::write_key(&writer, string("jsonrpc"));
json::write_string(&writer, string("2.0"));
json::write_key(&writer, string("id"));
json::write_int64(&writer, 7);
json::end_object(&writer);
string_t text = {};
if (json::finish(&writer, &text)) { ... }        // {"jsonrpc":"2.0","id":7}, 0-terminated
json::reset(&writer);                            // the next message, in the same memory
...
json::destroy(&writer);
```

`finish` hands out the message as a view into the buffer, until the next write, `reset` or
`destroy`, and only when it is one complete value with nothing latched. `save(&writer, path)` is
`finish` and a save (`filesystem::write`): the file holds the old bytes or the new ones, never half.
`= {}` writes, on the default allocator.

**One spelling per value.** A string escapes `"`, `\` and the control characters and nothing else:
`\b \f \n \r \t` where JSON has a short form, `\u00xx` in lower case otherwise (RFC 8785's choice);
`/`, DEL and every character past ASCII are written as they are. Bytes that are not UTF-8 are
written as U+FFFD and `writer.replaced` says so - an editor's buffer keeps a Latin-1 file's bytes as
they are, and a server that is sent them refuses the whole message. Integers are their digits.
Floats are core's round-trip text (`float64_to_round_trip_string`, `float32_to_round_trip_string`),
the same the `.pdoc` writes: the fewest `%.Ng` digits that read back to the value through its own
type's reader - `0.1` is `0.1`, a float32's `0.1` is `0.1` and not its double's seventeen digits.

**Compact by default**: no white space at all, so every message is one line, which NDJSON needs.
`indent` spaces a level for a file; an empty container stays `{}` or `[]`.

**`write_raw`** writes a value that is already JSON - what `read_raw` handed out, passed on unread
(an MCP tool's `inputSchema`). It is opened first, so text that is not one JSON value latches the
writer rather than being written; its tokens go out as they are, escapes and all - a lone
surrogate's escape is kept, which is what lets a value go back to the program that sent it - and the
white space between them does not, so a compact message stays one line whatever the raw text's
layout. In an indented message too a raw value goes out compact: laying it out again would be a
second parse and a second writer over it, for a value nobody reads by eye.

**What latches.** A latched writer appends nothing - one rule, in one place - so it writes nothing
more, `writer.failure` says why in words that live as long as the program, and `finish` refuses: a
message that would be wrong is never handed out. Two kinds of thing latch it:

- **a value JSON cannot hold**: a float that is not finite (JSON has no text for one, and `null` in
  its place would change the data without a word), nesting past `MAXIMUM_DEPTH` - `write_raw`'s
  levels counted in - a message past a `string_t`, raw text that is not JSON;
- **the caller's bug**: a value where a key is due, a key outside an object or where a value is due,
  a close that does not match what is open, a second value at the root, `finish` before the value
  is whole. Each is a `PYCO_ASSERT`-style assert carrying the failure's words, and where an app's
  assert handler returns, the same latch.

## The framer

Cuts a stream into messages - the bytes a pipe hands over, in whatever pieces they come - and
frames a message going out. It parses no JSON: a raw newline cannot occur in JSON text, so in
**`lines`** (ACP, MCP over stdio, Claude's `stream-json`) a line is a message, and in
**`content_length`** (LSP's base protocol) the header says how long the body is.

```cpp
json::framer_t framer = {};
json::init(allocator, &framer, {.framing = json::framing_t::content_length});
// each piece the pipe hands over:
json::feed(&framer, bytes, length);
string_t text = {};
for (json::taken_t taken; (taken = json::take(&framer, &text)) != json::taken_t::none;)
{
    if (taken == json::taken_t::message) { /* open_text it */ }
    if (taken == json::taken_t::dropped) { /* a message past the bound was passed over; the stream goes on */ }
    if (taken == json::taken_t::failed)  { /* framer.failure: the stream cannot be read past here */ break; }
}
// the pipe reached its end:
json::end_input(&framer);
```

- **`take`** hands out the next whole message as a span into the framer, valid **until the next
  `feed` or `take`** - open it, or copy what you keep, before either. A message is taken from the
  piece it ends in; nothing is held for the next one. Take until `none` after every feed: then the
  framer holds at most one message under the bound and the piece after it.
- **`lines`**: `\n` ends a message and a `\r` before it is not part of it; an empty line is no
  message. After `end_input`, a last line with no newline is handed out.
- **`content_length`**: header lines up to an empty line, each ending in `\r\n` (or `\n`), at most
  `MAXIMUM_HEADER_BYTES` (1024) long; `Content-Length` in any case, white space about its digits;
  every other line - `Content-Type` is LSP's only other - passed over. Then the body, that many bytes.
- **The bound** (`maximum_message_bytes`, `MAXIMUM_MESSAGE_BYTES` = 64 MiB by default). A message past
  it is **dropped**: `lines` passes over to the next newline, `content_length` passes over the stated
  length; its bytes are never held - what is already in the framer is let go and what comes after
  is dropped by `feed` as it arrives - and `take` reports it once, as `dropped`, counted in
  `framer.dropped`. The stream goes on.
- **A header that cannot be read** - a line with no `:`, a `Content-Length` that is not digits or is
  past 64 bits, two of them, an empty line before any, a line past `MAXIMUM_HEADER_BYTES` - and the
  input ending inside a message **fail the stream**: `take` says `failed`, `framer.failure` says why,
  and `feed` and `take` refuse from then on. No resync is guessed: a reader that hunts for the next
  thing that looks like `Content-Length:` inside a body it lost count of hands the app a message
  that never was.

**Going out**, `frame(framing, message, &frame)` says what is written before the message and after
it - `Content-Length: N\r\n\r\n` before it, or `\n` after it - so the message itself is never copied:
a caller writes `before`, the message, `after` (the process module's `write` queues each). In
`lines` it refuses a message with a newline in it (an indented one; the compact writer never makes
one) and an empty one.

## What is refused

| refused | why |
| --- | --- |
| nesting deeper than `MAXIMUM_DEPTH` (512), or `options.maximum_depth` when lower | a bound with no recursion anywhere - a bit per level - so a hundred thousand `[` fail like 513 |
| a message longer than a `string_t` holds | the offsets are 32 bits |
| anything but white space after the value | one message is one value (RFC 8259's grammar) |
| a byte order mark in a message | RFC 8259 section 8.1: never added to one. A file opener skips a UTF-8 one, as an editor on Windows may write it |
| UTF-16 and UTF-32 | JSON is UTF-8 (RFC 8259 section 8.1) |
| comments, trailing commas, `NaN`, `Infinity`, single quotes, `+1`, `01`, `.5`, `0x10` | not JSON, and no option opens them: every program this talks to writes strict JSON |

Any value may be the root, as RFC 8259 allows; that a protocol wants an object is the protocol's
check.

## JSONTestSuite

nst/JSONTestSuite (`test_parsing/`, pinned at `1ef36fa01286`) is 318 inputs: 95 `y_` every parser
must accept, 188 `n_` every parser must refuse, 35 `i_` the parser decides. Pointed at a clone,
`pyco-json-tests <its test_parsing directory>` sweeps them all:

- every `y_` is accepted, walked - every value read, a number as an int64, else a uint64, else a
  float64 - written through the writer, and the text written reopens and walks to the same text: a
  fixpoint after one pass;
- every `n_` is refused, at a byte inside the text, with a line and column that counting from the
  start gives, and words;
- every `i_` file is byte for byte the tree's inline copy of it, with the tree's outcome.

A sweep of no files, a file of another prefix, or an `i_` file the tree has no row for fails. The
suite is not vendored: its files are read from a clone, so a clone is what a sweep needs.

### The fuzz

Every run of `pyco-json-tests` fuzzes: seeded documents (`--seed N`, 14 by default; `--fuzz N`
documents, 1200 by default - about a second on debug), each

- **written and read back as written**: every kind, nested, compact or indented, with the rare
  string of 1 to 64 KiB holding bytes that are not UTF-8 (read back as U+FFFD), the rare number of
  10^4 to 10^5 digits (read back bit for bit as the platform's own strtod reads it), and the rare
  nest of 65 to 130 levels, objects and arrays mixed, past the bit stacks' first word;
- **mutated eight ways** - a byte changed, inserted or deleted, a span deleted or duplicated, two
  bytes swapped, the text cut short, a token inserted - each mutant in a heap block of exactly its
  size, so a read past it is one ASan sees: refused at a byte inside it with a line and column
  counting gives, or walked and written to a fixpoint, the walk stopping only on a number past a
  finite float64;
- every sixteenth **framed** with two small messages, both framings, and fed in random pieces and
  byte by byte: the same three messages out.

A failure's line names its seed and document, so `pyco-json-tests --seed N --fuzz <document + 1>`
reproduces it. Long runs go through `tests/json/long_fuzz.cmake` - a step's run (`-DSTEP=ON`: the
short seed 14 and six standing seeds, each run under lldb with its own limit) after a step that
touches `pyco_base/json/` or core's number text; a feature's run (`-DFRESH_FROM=<seed>`: sixty fresh
seeds) once a feature of the library's is finished. `tests/long_run.cmake` is what that runner and
the core suite's share.

### The implementation-defined inputs

The 35 `i_` inputs are our policy where the RFC leaves one open. Each is a case in
`pyco-json-tests` by its file's name, its bytes inline, in one table - so a change of policy fails
the standing suite, and the sweep shows the inline bytes are the suite's own:

| inputs | outcome |
| --- | --- |
| the ten lone-surrogate strings and keys (`i_string_invalid_lonely_surrogate`, `i_object_key_lone_2nd_surrogate`, ...) | open, `replaced`, U+FFFD where each surrogate was; strict refuses |
| the ten that are not UTF-8 (`i_string_invalid_utf-8`, `i_string_iso_latin_1`, `i_string_overlong_sequence_6_bytes`, ...) | open, `replaced`, U+FFFD for each byte that is not UTF-8; strict refuses |
| `i_number_huge_exp`, `i_number_neg_int_huge_exp`, `i_number_pos_double_huge_exp`, `i_number_real_neg_overflow`, `i_number_real_pos_overflow` | open; `read_float64` refuses (past a finite double) |
| `i_number_double_huge_neg_exp`, `i_number_real_underflow` | open; `read_float64` reads 0 |
| `i_number_too_big_neg_int`, `i_number_too_big_pos_int`, `i_number_very_big_negative_int` | open; the integer reads refuse, `read_float64` reads the nearest double |
| `i_structure_500_nested_arrays` | opens |
| `i_structure_UTF-8_BOM_empty_object` | `open_text` refuses; the file opener skips the mark |
| `i_string_UTF-16LE_with_BOM`, `i_string_utf16BE_no_BOM`, `i_string_utf16LE_no_BOM` | refused |
