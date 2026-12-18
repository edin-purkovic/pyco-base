#pragma once
// pyco_json.h - JSON for talking to other programs (libpyco-json.a).
//
// The language servers, the agents and Claude's own stream all speak JSON - LSP framed by a
// Content-Length header, ACP and MCP over stdio and Claude's stream-json one message per line -
// and so, later, does glTF. pyco base's own data stays `.pdoc` (docs/document.md): JSON is for
// programs pyco base does not control, so it lives outside pyco_base.h, in an archive an app
// links only when it talks to one. See docs/json.md.
//
// **One complete message at a time.** Both framings find a message's end without parsing JSON -
// a raw newline cannot occur in JSON text (RFC 8259 section 7), and LSP's header gives the
// length - so nothing is parsed before its last byte has arrived, and nothing needs a reader that
// resumes in the middle of a token. The message is the unit of memory, as the `.pdoc` record is.
//
// **Validated whole at open, then pulled.** `open_text` makes one pass over every byte - the
// grammar, the escapes, UTF-8, the depth, nothing but white space after the value - and a message
// that fails it is refused whole, before the app has acted on any part of it. A cursor then walks
// what is known to be well formed: a read fails only when the value is not what the caller
// expected, the latch the `.pdoc` reader has - the first failure sticks, later reads return false
// and leave their outputs alone, so a caller chains reads and checks once.
//
// **A cursor is a position, so copying one is a checkpoint.** Keys arrive in any order - nothing
// in JSON-RPC puts "method" before "params" - and a copy taken where an object begins finds each
// of them, with no tree:
//
//     json::message_t message = {};
//     if (!json::open_text(allocator, text, length, &message)) { ... message.failure ... }
//     json::cursor_t root = json::root(&message);
//     json::read_object(&root);
//     string_t method = {};
//     json::cursor_t at = root;
//     json::find(&at, string("method")) && json::read_string(&at, &method);
//     int64_t id = 0;                                     // untouched when "id" is missing
//     at = root;
//     json::find(&at, string("id")) && json::read_int64(&at, &id);
//     json::close(&message);
//
// **Text.** A string is a view into the message when nothing in it is escaped; otherwise it is
// decoded into the message's arena, and lives until `close` either way. A lone surrogate (an
// escape `\ud800` with no partner, which a JavaScript `.slice` makes out of a pair) and bytes that
// are not UTF-8 read as U+FFFD, and the message says so in `replaced`; `options.strict` refuses
// them instead, as I-JSON (RFC 7493) does. Never WTF-8: every string pyco base hands on is UTF-8.
//
// **Numbers.** Integers exact to 64 bits and range-checked, `1.5` and `1e3` refused as integers,
// as the `.pdoc` reader refuses them. Doubles correctly rounded, through core's one conversion
// (`string_to_float64`), and a float32 through its own (`string_to_float32`), never a double
// rounded again. A number past a finite double (`1e400`) is refused; one under the smallest
// reads as 0.
//
// **What is refused.** Nesting deeper than `MAXIMUM_DEPTH` (no recursion anywhere: a bit per
// level), a message longer than a `string_t` holds, any text after the value, a byte order mark
// in a message (a file opener skips one), and every extension - comments, trailing commas, NaN,
// Infinity, single quotes. **A key that appears twice** is valid JSON (RFC 8259 says SHOULD be
// unique), so the message opens and `next_key` hands both to the app; but `find` refuses it,
// rather than choosing the first or the last, which is the disagreement between parsers that
// becomes a security hole.
//
// **Failures are the message's own record**, never `set_error`: a peer that sends garbage is the
// app's to judge and to log, and must not flood pyco base's log. The cursor that failed latches;
// the message keeps the first failure's place and words.
//
// **The writer** is the mirror: tokens in, the punctuation its own - a comma before every member
// and element after the first, a colon after every key - so a message it finishes is JSON, and
// one spelling of it: strings escape `"`, `\` and the control characters and nothing else (the
// short forms where JSON has one, `\u00xx` in lower case otherwise), numbers are the text that
// reads back to the same value (core's round-trip pair), and bytes that are not UTF-8 are written
// as U+FFFD, with `replaced` set, rather than sent where a peer would refuse the whole message.
// Compact by default, which is every NDJSON message; `indent` spaces a level for a file.
//
//     json::writer_t writer = {};
//     json::init(allocator, &writer);
//     json::begin_object(&writer);
//     json::write_key(&writer, string("jsonrpc"));
//     json::write_string(&writer, string("2.0"));
//     json::write_key(&writer, string("id"));
//     json::write_int64(&writer, 7);
//     json::end_object(&writer);
//     string_t text = {};
//     if (json::finish(&writer, &text)) { ... send text ... }   // {"jsonrpc":"2.0","id":7}
//     json::destroy(&writer);
//
// **The framer** cuts a stream into messages - the bytes a pipe hands over, in whatever pieces they
// come - and frames a message going out. Two framings: `lines`, one message a line (ACP, MCP over
// stdio, Claude's stream-json), and `content_length`, LSP's header and body. Fed any pieces, it
// hands out each whole message as one span:
//
//     json::framer_t framer = {};
//     json::init(allocator, &framer, {.framing = json::framing_t::content_length});
//     ... a piece of the pipe's output arrives:
//     json::feed(&framer, bytes, length);
//     string_t text = {};
//     for (json::taken_t taken; (taken = json::take(&framer, &text)) != json::taken_t::none;)
//     {
//         if (taken == json::taken_t::message) { json::open_text(allocator, text.data, text.length, &message); ... }
//         if (taken == json::taken_t::failed) { ... framer.failure: the stream cannot be read past here }
//     }
//
// Follows pyco_base.h's conventions: structs only, zero is valid, allocators explicit.

#include "pyco_base.h"

namespace pyco
{
    namespace json
    {
        constexpr uint32_t MAXIMUM_DEPTH = 512;                         // levels of nesting; what a cursor's bit stack holds
        constexpr uint32_t MAXIMUM_MESSAGE_BYTES = 64u * 1024u * 1024u; // the framer's bound on one message, by default
        constexpr uint32_t MAXIMUM_HEADER_BYTES = 1024;                 // the framer's bound on one line of an LSP header

        enum class kind_t : uint32_t
        {
            none = 0, // no value here: the cursor failed, or is at the end of a container
            object,
            array,
            string,
            number,
            boolean,
            null,
        };

        struct options_t
        {
            uint32_t maximum_depth; // 0 -> MAXIMUM_DEPTH; larger is MAXIMUM_DEPTH
            bool strict;            // refuse lone surrogates and bytes that are not UTF-8 (I-JSON), rather than read them as U+FFFD
        };

        // Where a message failed and why: the open pass's refusal, or the first read that found a
        // value other than the one it asked for. Bounded as error() is.
        struct failure_t
        {
            uint64_t offset;               // the byte, in the message
            uint32_t line;                 // 1-based; 0 = none
            uint32_t column;               // 1-based, a byte
            char message[LOG_BUFFER_SIZE]; // the words alone, e.g. "expected ',' or '}' after a member, got 'x'"
        };

        // A container of an opened message, in the order containers open: where it closes, and the
        // ordinal of the first container that is not inside it. The open pass, which walks every byte
        // anyway, builds them; a cursor passes a container in one step by them, so
        // find, skip, leave and read_raw cost what a container's members are, not its bytes.
        struct _container_t
        {
            uint32_t end;   // the offset of its closing bracket
            uint32_t after; // the ordinal of the next container not inside it
        };

        // An opened message. `open_text` makes one, `close` ends it; it owns the arena decoded
        // strings live in, the index of its containers (8 bytes each) and the record of the first
        // failure. Never copied: cursors point at it. `= {}` is no message - a cursor on it reads nothing.
        struct message_t
        {
            const char *text; // the bytes: the caller's (open_text) or the file's (open)
            uint32_t length;
            allocator_t *allocator;
            uint32_t maximum_depth;
            bool strict;
            bool replaced; // a string held a lone surrogate or bytes that are not UTF-8, and reads as U+FFFD there
            bool failed;   // open refused the message, or a read failed: `failure` says where
            failure_t failure;
            bool _opened;                     // the open pass passed it: root() gives a cursor that reads
            list_t<_container_t> _containers; // every container, in the order they open
            arena_t _arena;                   // decoded strings, long numbers
            allocator_t _arena_allocator;
            char *_owned; // open(): the file's bytes, read with `allocator`
            size_t _owned_size;
        };

        // A position in a message: where the next read starts, how deep it is and in what. A value
        // of a few words - copying one is a checkpoint, and costs no buffer.
        struct cursor_t
        {
            message_t *message;
            uint32_t offset;                       // the next byte
            uint32_t depth;                        // open containers
            uint64_t _objects[MAXIMUM_DEPTH / 64]; // a bit per level: set for an object, clear for an array
            bool failed;                           // a read failed: every later read returns false
            bool missing;                          // find found no such key: failed, but no failure recorded - a lookup miss
            bool _pending;                         // a value is ahead: the root, or after next_key, next_element or find
            uint32_t _container;                   // the ordinal of the next container to open at or after `offset`
        };

        // ---- opening ---------------------------------------------------------------------
        // One pass over every byte; false and `message.failure` when the text is not one JSON value
        // and white space. `text` is the caller's and must outlive the message: strings are views
        // into it. A byte order mark is refused here - a protocol message never has one. A live
        // message is closed first.
        bool open_text(allocator_t *allocator, const char *text, size_t length, message_t *message, const options_t &options = {});
        // A file, read whole (a .gltf, a settings file another program wrote): a UTF-8 byte order
        // mark is skipped, as an editor on Windows may write one. A file that cannot be read fails
        // with filesystem's error() in `message.failure`.
        bool open(allocator_t *allocator, const char *path, message_t *message, const options_t &options = {});
        void close(message_t *message);

        cursor_t root(message_t *message); // a cursor at the message's value; failed when the message did not open

        // ---- the cursor --------------------------------------------------------------------
        // A container is entered by read_object / read_array and walked by next_key / next_element,
        // which return false at its end and step out of it. A value the caller did not read is
        // passed over by the next next_key or next_element, so a walk reads only what it wants.
        kind_t peek(const cursor_t *cursor);            // the kind of the value ahead; none when there is none, or the cursor failed
        bool read_object(cursor_t *cursor);             // enters the object ahead
        bool next_key(cursor_t *cursor, string_t *key); // the next member's key, the cursor on its value; false at '}', which it passes
        bool read_array(cursor_t *cursor);              // enters the array ahead
        bool next_element(cursor_t *cursor);            // the cursor on the next element; false at ']', which it passes
        // The member `key` of the object the cursor is in, searched from the cursor to the object's
        // end; true leaves the cursor on its value. A key that is not there is a lookup miss -
        // `failed` and `missing`, no failure recorded - so `int32_t size = 12; json::find(&at,
        // key) && json::read_int32(&at, &size);` keeps the default. A key that is there twice in
        // what was searched is a failure: neither copy is chosen.
        bool find(cursor_t *cursor, string_t key);
        bool leave(cursor_t *cursor);                   // passes the rest of the container the cursor is in, and steps out of it
        bool skip(cursor_t *cursor);                    // passes the value ahead, whatever it is
        bool read_raw(cursor_t *cursor, string_t *raw); // the value ahead's exact bytes, for a caller who passes it on unread

        bool read_string(cursor_t *cursor, string_t *value);                                         // a view into the message, or decoded into its arena: lives until close
        bool read_text(cursor_t *cursor, allocator_t *allocator, string_t *value);                   // a copy, 0-terminated, exact size: free(data, length + 1)
        bool read_enum(cursor_t *cursor, const char *const *names, uint32_t count, uint32_t *value); // a string -> its index in names
        bool read_int32(cursor_t *cursor, int32_t *value);                                           // integer syntax only (1.5 and 1e3 refused), range checked
        bool read_uint32(cursor_t *cursor, uint32_t *value);
        bool read_int64(cursor_t *cursor, int64_t *value);
        bool read_uint64(cursor_t *cursor, uint64_t *value);
        bool read_float32(cursor_t *cursor, float32_t *value); // a number, correctly rounded; refused past the type's finite range
        bool read_float64(cursor_t *cursor, float64_t *value);
        bool read_bool(cursor_t *cursor, bool *value);
        bool read_null(cursor_t *cursor);

        // ---- the writer ----------------------------------------------------------------------
        // Tokens into a growing buffer of the writer's own. A misuse - a value where a key is due, a
        // key outside an object, a close that does not match, a second value at the root, a finish
        // before the value is whole - is the caller's bug: an assert, its words the failure's, and,
        // where an app's assert handler returns, the same latch a value JSON cannot hold takes (a
        // float that is not finite, nesting past MAXIMUM_DEPTH, a message past a string_t, raw text
        // that is not JSON). A latched writer writes nothing more, `failure` says what happened, and
        // `finish` refuses: a message that would be wrong is never handed out. `= {}` writes, on the
        // default allocator.
        struct writer_options_t
        {
            uint32_t indent; // spaces a level; 0 is compact - no white space at all, every NDJSON message
        };

        struct writer_t
        {
            list_t<char> bytes; // what is written so far
            uint32_t indent;
            uint32_t depth;                          // open containers
            bool replaced;                           // a string held bytes that are not UTF-8, written as U+FFFD
            bool failed;                             // latched: nothing more is written, and finish refuses
            const char *failure;                     // why, in words that live as long as the program; null while none
            uint64_t _objects[MAXIMUM_DEPTH / 64];   // a bit per level: set for an object
            uint64_t _populated[MAXIMUM_DEPTH / 64]; // a bit per level: it has a member or an element, so the next needs a comma
            bool _key_written;                       // in an object: a key is written and its value is due
            bool _root_written;                      // the message's one value is complete
        };

        void init(allocator_t *allocator, writer_t *writer, const writer_options_t &options = {}); // a live writer is destroyed first
        void destroy(writer_t *writer);
        void reset(writer_t *writer); // a new message in the same buffer: its memory is kept, what was written is not

        void begin_object(writer_t *writer);
        void end_object(writer_t *writer);
        void begin_array(writer_t *writer);
        void end_array(writer_t *writer);
        void write_key(writer_t *writer, string_t key);
        void write_string(writer_t *writer, string_t value);
        void write_int64(writer_t *writer, int64_t value);
        void write_uint64(writer_t *writer, uint64_t value);
        void write_float64(writer_t *writer, float64_t value); // the text that reads back to it; not finite: a latch, never `null`
        void write_float32(writer_t *writer, float32_t value); // read back as a float32: 0.1f is 0.1
        void write_bool(writer_t *writer, bool value);
        void write_null(writer_t *writer);
        // A value already JSON - what read_raw handed out, passed on unread. It is opened first,
        // so text that is not one JSON value latches the writer rather than being written; its
        // tokens are written as they are - escapes and all, a lone surrogate's among them - and
        // the white space between them is not, so it never breaks a message into lines.
        void write_raw(writer_t *writer, string_t raw);

        // The message, when it is one complete value and nothing latched: a view into the writer's
        // buffer, 0-terminated, until the next write, reset or destroy. False otherwise.
        bool finish(writer_t *writer, string_t *text);
        // finish, then the text written to `path` as a save (filesystem::write): the file holds the
        // old bytes or the new ones, never half. False when finish is, or the write fails (error()).
        bool save(writer_t *writer, const char *path);

        // ---- the framer ----------------------------------------------------------------------
        // A stream of messages, cut and framed. Neither framing parses JSON: a raw newline cannot
        // occur in JSON text (RFC 8259 section 7), so a line is a message, and LSP's header gives a
        // length. Memory is one message under the bound and the piece fed after it, provided every
        // feed is followed by takes until `none` - the loop above.
        enum class framing_t : uint32_t
        {
            lines = 0,      // a message a line: '\n' ends it, and a '\r' before it is not part of it; an empty line is none
            content_length, // LSP's base protocol: "Content-Length: N" (any case), other header lines passed over, an empty line, N bytes
        };

        struct framer_options_t
        {
            framing_t framing;
            uint32_t maximum_message_bytes; // 0 -> MAXIMUM_MESSAGE_BYTES
        };

        // What a take found.
        enum class taken_t : uint32_t
        {
            none = 0, // no whole message yet: feed more
            message,  // one message, in the span handed out
            dropped,  // a message past the bound, passed over and never held: `lines` drops to the next
                      // newline, `content_length` the stated length. The stream goes on; take again.
            failed,   // an LSP header that cannot be read, or the input ended inside a message: no
                      // resync is guessed, the stream is over - `failure` says why
        };

        struct framer_t
        {
            framing_t framing;
            uint32_t maximum_message_bytes;
            uint32_t dropped;    // messages passed over for the bound, since init
            bool failed;         // the stream cannot be read past here; feed and take refuse
            const char *failure; // why, in words that live as long as the program; null while none
            list_t<char> _bytes; // fed and not yet handed out
            uint32_t _consumed;  // at the front of _bytes: handed out or passed over, and gone at the next feed or take
            uint32_t _searched;  // lines: of the line being waited for, the bytes already searched for its newline
            bool _dropping;      // lines: passing over a line past the bound, to its newline
            uint64_t _skipping;  // content_length: of a body past the bound, the bytes still to pass over
            bool _in_body;       // content_length: the header read, the body awaited
            bool _has_length;    // content_length: a Content-Length line was read
            uint64_t _length;    // content_length: what it said
            bool _ended;         // end_input: no more bytes will come
        };

        void init(allocator_t *allocator, framer_t *framer, const framer_options_t &options = {}); // a live framer is destroyed first
        void destroy(framer_t *framer);
        bool feed(framer_t *framer, const void *bytes, size_t length); // the next piece of the stream; false once failed
        // The next whole message: `message` is a span into the framer, until the next feed or take.
        taken_t take(framer_t *framer, string_t *message);
        // No more bytes will come (the pipe reached its end): `lines` hands out a last line that had no
        // newline; `content_length` fails if the input stopped inside a message.
        void end_input(framer_t *framer);

        // A message going out: what is written before it and after it - LSP's header, or the newline
        // that ends a line - so the message itself is never copied. False when it cannot be framed:
        // in `lines`, an empty message, or one with a newline in it (an indented message).
        struct frame_t
        {
            char before[48];
            uint32_t before_length;
            const char *after;
            uint32_t after_length;
        };
        bool frame(framing_t framing, string_t message, frame_t *out);
    } // namespace json
} // namespace pyco
