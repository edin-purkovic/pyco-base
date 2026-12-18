// pyco-json-tests - the JSON library, headless. Exit 0 on pass, every allocation leak-checked.
//
// A case per rule of RFC 8259 the open pass enforces, per choice the reader made where the RFC
// leaves one open (lone surrogates and bytes that are not UTF-8 read as U+FFFD, a key twice
// refused at its lookup, a byte order mark refused in a message and skipped in a file), and per
// read: the latch, the lookup miss, checkpoints, the walk. JSONTestSuite's 35 implementation-
// defined inputs are cases here, each by its file's name (nst/JSONTestSuite at 1ef36fa01286,
// test_parsing/i_*), so a change of policy fails this suite and not only a sweep. Those inputs are
// JSONTestSuite's, under the MIT license: LICENSE-JSONTestSuite.txt beside this file.
//
//   pyco-json-tests [--seed N] [--fuzz N] [--time-limit S] [<JSONTestSuite's test_parsing directory>]
//
// The fuzz runs in every run: documents generated and written, read back as written, mutated eight
// ways each and refused in place or walked to a fixpoint, and every sixteenth framed and fed in
// pieces. --seed (14) and --fuzz (documents) size it; a failure's line names the seed that
// reproduces it. tests/json/long_fuzz.cmake runs it long.
//
// Pointed at the suite's test_parsing/ (a clone at 1ef36fa01286), it sweeps every file: each y_
// accepted, walked, written and reopened to the same text; each n_ refused with its place inside
// the text; each i_ byte for byte the tree's row, with the row's outcome.

#include "pyco_json.h"
#include "../watchdog.h"
#include "../peak_memory.h"        // the line at exit with the run's peak memory
#include "../refusing_allocator.h" // an allocator that refuses on cue
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <float.h>
#if defined(_WIN32)
#include <process.h>
#define PYCO_TEST_PROCESS_ID() ((uint32_t)_getpid())
#else
#include <unistd.h>
#define PYCO_TEST_PROCESS_ID() ((uint32_t)getpid())
#endif

using namespace pyco;

static uint64_t g_checks; // 64 bits, as a long fuzz makes billions
static uint64_t g_failures;

#define CHECK(expression)                                                \
    do                                                                   \
    {                                                                    \
        g_checks++;                                                      \
        if (!(expression))                                               \
        {                                                                \
            g_failures++;                                                \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expression); \
        }                                                                \
    } while (0)

// A table's row: the row's name with the line, so a failure says which input.
#define CHECK_ROW(name, expression)                                                  \
    do                                                                               \
    {                                                                                \
        g_checks++;                                                                  \
        if (!(expression))                                                           \
        {                                                                            \
            g_failures++;                                                            \
            printf("FAIL %s:%d: %s: %s\n", __FILE__, __LINE__, (name), #expression); \
        }                                                                            \
    } while (0)

// A literal's bytes, NULs among them: the UTF-16 inputs have them.
#define BYTES(literal) literal, sizeof(literal) - 1

static allocator_t *g_allocator;

// ---- helpers ----------------------------------------------------------------------------

static bool _open(const char *text, json::message_t *message, const json::options_t &options = {})
{
    return json::open_text(g_allocator, text, strlen(text), message, options);
}

static bool _equals(string_t value, const char *wanted)
{
    return string_equals(value, string(wanted));
}

static bool _inside(const json::message_t &message, string_t value)
{
    return value.data >= message.text && value.data + value.length <= message.text + message.length;
}

// Refused at open: where, and the words.
static void _refused(const char *name, const char *text, size_t length, uint64_t offset, const char *words, const json::options_t &options = {})
{
    json::message_t message = {};
    CHECK_ROW(name, !json::open_text(g_allocator, text, length, &message, options));
    CHECK_ROW(name, message.failed);
    CHECK_ROW(name, message.failure.offset == offset);
    CHECK_ROW(name, strstr(message.failure.message, words) != nullptr);
    if (message.failure.offset != offset || !strstr(message.failure.message, words))
    {
        printf("      at %llu: %s\n", (unsigned long long)message.failure.offset, message.failure.message);
    }
    json::cursor_t cursor = json::root(&message);
    CHECK_ROW(name, cursor.failed && json::peek(&cursor) == json::kind_t::none);
    json::close(&message);
}

static void _accepted(const char *name, const char *text, const json::options_t &options = {})
{
    json::message_t message = {};
    bool opened = _open(text, &message, options);
    CHECK_ROW(name, opened);
    if (!opened)
    {
        printf("      at %llu: %s\n", (unsigned long long)message.failure.offset, message.failure.message);
    }
    json::close(&message);
}

// ---- the open pass: RFC 8259's grammar, every byte once -----------------------------------

static void test_grammar()
{
    _accepted("empty object", "{}");
    _accepted("empty array", "[]");
    _accepted("a scalar root", "0");
    _accepted("minus zero", "-0");
    _accepted("a string root", "\"\"");
    _accepted("literals", "[true, false, null]");
    _accepted("white space all round", " \t\r\n[ 1 , 2.5e-3 , -0.0 , \"a\" , 1E+2 ] \n");
    _accepted("nested", "{\"a\": {\"b\": [[], {}, [{\"c\": null}]]}}");
    _accepted("every escape", "\"\\\" \\\\ \\/ \\b \\f \\n \\r \\t \\u00e9 \\uD834\\uDD1E\"");

    _refused("empty", BYTES(""), 0, "no value: the text is empty");
    _refused("white space", BYTES(" \n"), 2, "only white space");
    _refused("an element missing", BYTES("[1,]"), 3, "expected a value, got ']'");
    _refused("a value missing at the end", BYTES("[1,"), 3, "expected a value, got the end of the text");
    _refused("a form feed is no white space", BYTES("[\f1]"), 1, "expected a value, got byte 0x0c"); // RFC 8259's white space is four bytes
    _refused("a comma missing", BYTES("[1 2]"), 3, "expected ',' or ']' after an element, got '2'");
    _refused("a colon missing", BYTES("{\"a\" 1}"), 5, "expected ':' after the key, got '1'");
    _refused("a key not a string", BYTES("{1:2}"), 1, "expected a key (a string) or '}', got '1'");
    _refused("a trailing comma in an object", BYTES("{\"a\":1,}"), 7, "expected a key (a string) after ',', got '}'");
    _refused("a trailing comma in an array", BYTES("[1,2,]"), 5, "expected a value, got ']'");
    _refused("an object that never closes", BYTES("{\"a\":1"), 6, "expected ',' or '}' after a member, got the end of the text");
    _refused("brackets crossed", BYTES("[1}"), 2, "expected ',' or ']' after an element, got '}'");
    _refused("a leading zero", BYTES("01"), 0, "a leading zero");
    _refused("a minus alone", BYTES("-"), 1, "expected a digit after '-', got the end of the text");
    _refused("a point without a digit", BYTES("1."), 2, "expected a digit after '.'");
    _refused("a point first", BYTES(".5"), 0, "expected a value, got '.'");
    _refused("an exponent without a digit", BYTES("1e+"), 3, "expected a digit in the exponent");
    _refused("a plus sign", BYTES("+1"), 0, "expected a value, got '+'");
    _refused("hexadecimal", BYTES("0x10"), 1, "text after the value: 'x'");
    _refused("NaN", BYTES("NaN"), 0, "expected a value, got 'N'");
    _refused("Infinity", BYTES("[-Infinity]"), 2, "expected a digit after '-', got 'I'");
    _refused("a comment", BYTES("// c\n1"), 0, "expected a value, got '/'");
    _refused("single quotes", BYTES("['a']"), 1, "expected a value, got '''");
    _refused("a literal cut short", BYTES("tru"), 0, "expected a value, got 't'");
    _refused("text after the value", BYTES("[1] x"), 4, "text after the value: 'x'");
    _refused("two values", BYTES("{} {}"), 3, "text after the value: '{'");
    _refused("a NUL after the value", BYTES("1\0"), 1, "text after the value: byte 0x00");

    // Strings: what must be escaped and what cannot be.
    _refused("a string that never ends", BYTES("[\"abc"), 1, "a string that never ends");
    _refused("a backslash at the end", BYTES("\"\\"), 0, "a string that never ends");
    _refused("an escape JSON has not", BYTES("\"a\\x\""), 2, "an escape JSON does not have: '\\' then 'x'");
    _refused("an escaped apostrophe", BYTES("\"\\'\""), 1, "an escape JSON does not have");
    _refused("\\u short of four digits", BYTES("\"\\u12\""), 1, "'\\u' must be followed by four hex digits");
    _refused("\\u with a digit that is not hex", BYTES("\"\\u12g4\""), 1, "four hex digits");
    _refused("a raw newline", BYTES("\"a\nb\""), 2, "a control character (byte 0x0a) in a string");
    _refused("a raw tab", BYTES("\"\t\""), 1, "byte 0x09");
    _refused("a raw NUL", BYTES("\"\0\""), 1, "byte 0x00");

    // Where a failure is: the byte, its line and its column.
    json::message_t message = {};
    const char *text = "{\n  \"a\": x\n}";
    CHECK(!_open(text, &message));
    CHECK(message.failure.offset == 9 && message.failure.line == 2 && message.failure.column == 8);
    json::close(&message);
}

// ---- hostile input: depth, sizes, byte order marks -------------------------------------

static void test_bounds()
{
    // MAXIMUM_DEPTH levels open; one more does not - and a hundred thousand fail the same way, in
    // a loop over a bit stack, never a recursion (JSONTestSuite's n_structure_100000_opening_arrays).
    list_t<char> nested = {};
    list_init(&nested, g_allocator);
    for (uint32_t level = 0; level < json::MAXIMUM_DEPTH; level++)
    {
        list_push(&nested, '[');
    }
    for (uint32_t level = 0; level < json::MAXIMUM_DEPTH; level++)
    {
        list_push(&nested, ']');
    }
    json::message_t message = {};
    CHECK(json::open_text(g_allocator, nested.data, nested.length, &message));
    json::cursor_t cursor = json::root(&message);
    uint32_t entered = 0;
    while (json::read_array(&cursor))
    {
        entered++;
        if (!json::next_element(&cursor))
        {
            break;
        }
    }
    CHECK(entered == json::MAXIMUM_DEPTH && !cursor.failed);
    json::close(&message);

    list_clear(&nested);
    for (uint32_t level = 0; level <= json::MAXIMUM_DEPTH; level++)
    {
        list_push(&nested, '[');
    }
    for (uint32_t level = 0; level <= json::MAXIMUM_DEPTH; level++)
    {
        list_push(&nested, ']');
    }
    _refused("one level past the maximum", nested.data, nested.length, json::MAXIMUM_DEPTH, "nesting deeper than 512 levels");

    list_clear(&nested);
    for (uint32_t level = 0; level < 100000; level++)
    {
        list_push(&nested, '[');
    }
    _refused("n_structure_100000_opening_arrays", nested.data, nested.length, json::MAXIMUM_DEPTH, "nesting deeper than 512 levels");
    list_free(&nested);

    // A lower bound by the options, and one above the maximum is the maximum.
    json::options_t shallow = {};
    shallow.maximum_depth = 2;
    _accepted("two levels under a bound of two", "[{\"a\": 1}]", shallow);
    _refused("three levels under a bound of two", BYTES("[{\"a\": []}]"), 7, "nesting deeper than 2 levels", shallow);
    json::options_t deep = {};
    deep.maximum_depth = 100000;
    CHECK(_open("[]", &message, deep) && message.maximum_depth == json::MAXIMUM_DEPTH);
    json::close(&message);

    // A byte order mark is refused in a message (RFC 8259 section 8.1: never added to one), and so
    // is UTF-16 or UTF-32 with or without one - JSONTestSuite's inputs of those are rows of the
    // implementation-defined table below.
    _refused("n_structure_UTF8_BOM_no_data", BYTES("\xef\xbb\xbf"), 0, "a byte order mark");

    // A message is opened again in place: the live one is closed first, which the leak check sees.
    CHECK(_open("[\"a\\n\"]", &message));
    cursor = json::root(&message);
    string_t decoded = {};
    CHECK(json::read_array(&cursor) && json::next_element(&cursor) && json::read_string(&cursor, &decoded) && !_inside(message, decoded));
    CHECK(_open("{}", &message));
    json::close(&message);
    json::close(&message); // twice is nothing
    json::message_t zero = {};
    json::close(&zero);
}

// ---- the file opener ------------------------------------------------------------------------

struct _logged_t
{
    uint32_t errors;
};

static void _log_write(void *user_data, log_level_t level, const char *message)
{
    PYCO_UNUSED(message);
    if (level == log_level_t::error)
    {
        ((_logged_t *)user_data)->errors++;
    }
}

static void test_file()
{
    char application[64];
    snprintf(application, sizeof(application), "json-tests-%u", PYCO_TEST_PROCESS_ID());
    char *directory = filesystem::preferences_path(g_allocator, "pyco", application);
    CHECK(directory != nullptr);
    if (!directory)
    {
        return;
    }
    char *path = string_format(g_allocator, "%swith_mark.json", directory); // preferences_path ends in its separator
    CHECK(filesystem::write_text(path, "\xef\xbb\xbf{\"a\": 1}"));

    // A file may carry a UTF-8 byte order mark, as an editor on Windows writes one: skipped.
    json::message_t message = {};
    CHECK(json::open(g_allocator, path, &message));
    json::cursor_t cursor = json::root(&message);
    int32_t value = 0;
    CHECK(json::read_object(&cursor) && json::find(&cursor, string("a")) && json::read_int32(&cursor, &value) && value == 1);
    CHECK(message.length == 8 && message.text[0] == '{');
    json::close(&message);

    // A file that is not there: filesystem's words in the record. That a file cannot be read is
    // filesystem's failure, and it says so in the log as every read does; held here, not printed.
    char *missing = string_format(g_allocator, "%snot_there.json", directory);
    _logged_t logged = {};
    log_sink_t sink = {_log_write, &logged};
    log_add_sink(sink);
    log_set_console(false);
    CHECK(!json::open(g_allocator, missing, &message));
    log_set_console(true);
    log_remove_sink(&logged);
    CHECK(message.failed && strstr(message.failure.message, "not_there.json") != nullptr);
    CHECK(logged.errors == 1);
    json::close(&message);

    // save: the writer's message, as a save, opened back.
    json::writer_t writer = {};
    json::init(g_allocator, &writer);
    json::begin_object(&writer);
    json::write_key(&writer, string("a"));
    json::write_int64(&writer, 2);
    json::end_object(&writer);
    CHECK(json::save(&writer, path));
    json::destroy(&writer);
    CHECK(json::open(g_allocator, path, &message));
    cursor = json::root(&message);
    CHECK(json::read_object(&cursor) && json::find(&cursor, string("a")) && json::read_int32(&cursor, &value) && value == 2);
    CHECK(message.length == 7);
    json::close(&message);

    filesystem::remove(path);
    filesystem::remove_recursive(directory);
    free(g_allocator, missing, strlen(missing) + 1);
    free(g_allocator, path, strlen(path) + 1);
    free(g_allocator, directory, strlen(directory) + 1);
}

// ---- strings ----------------------------------------------------------------------------------

// The first element of an array, or the first key of an object, read as a string.
static bool _first_string(const json::message_t &message, string_t *value)
{
    json::cursor_t cursor = json::root((json::message_t *)&message);
    if (json::peek(&cursor) == json::kind_t::object)
    {
        return json::read_object(&cursor) && json::next_key(&cursor, value);
    }
    return json::read_array(&cursor) && json::next_element(&cursor) && json::read_string(&cursor, value);
}

static void test_strings()
{
    // A view when nothing is escaped, decoded when something is.
    json::message_t message = {};
    CHECK(_open("[\"plain\", \"caf\xc3\xa9\", \"a\\nb\\u00e9\\ud83d\\ude00\", \"\\\"\\\\\\/\\b\\f\\n\\r\\t\", \"\\u0000\"]", &message));
    CHECK(!message.replaced);
    json::cursor_t cursor = json::root(&message);
    string_t value = {};
    CHECK(json::read_array(&cursor));
    CHECK(json::next_element(&cursor) && json::read_string(&cursor, &value) && _equals(value, "plain") && _inside(message, value));
    CHECK(json::next_element(&cursor) && json::read_string(&cursor, &value) && _equals(value, "caf\xc3\xa9") && _inside(message, value));
    CHECK(json::next_element(&cursor) && json::read_string(&cursor, &value) && _equals(value, "a\nb\xc3\xa9\xf0\x9f\x98\x80") && !_inside(message, value));
    CHECK(value.data[value.length] == 0);
    CHECK(json::next_element(&cursor) && json::read_string(&cursor, &value) && _equals(value, "\"\\/\b\f\n\r\t"));
    CHECK(json::next_element(&cursor) && json::read_string(&cursor, &value) && value.length == 1 && value.data[0] == 0); // \u0000 is a NUL, and the length says so
    CHECK(!json::next_element(&cursor) && !cursor.failed);
    json::close(&message);

    // read_text copies, 0-terminated, into the caller's allocator, view or not.
    CHECK(_open("[\"plain\", \"x\\ty\"]", &message));
    cursor = json::root(&message);
    string_t copy = {};
    CHECK(json::read_array(&cursor) && json::next_element(&cursor) && json::read_text(&cursor, g_allocator, &copy));
    CHECK(_equals(copy, "plain") && !_inside(message, copy) && copy.data[copy.length] == 0);
    free(g_allocator, (void *)copy.data, copy.length + 1);
    CHECK(json::next_element(&cursor) && json::read_text(&cursor, g_allocator, &copy) && _equals(copy, "x\ty"));
    free(g_allocator, (void *)copy.data, copy.length + 1);
    json::close(&message);

    // A key is a string too: decoded when escaped, and found by what it decodes to.
    CHECK(_open("{\"a\\u0062\": 1, \"plain\": 2}", &message));
    cursor = json::root(&message);
    string_t key = {};
    CHECK(json::read_object(&cursor) && json::next_key(&cursor, &key) && _equals(key, "ab") && !_inside(message, key));
    CHECK(json::next_key(&cursor, &key) && _equals(key, "plain") && _inside(message, key));
    cursor = json::root(&message);
    int32_t number = 0;
    CHECK(json::read_object(&cursor) && json::find(&cursor, string("ab")) && json::read_int32(&cursor, &number) && number == 1);
    json::close(&message);

    // A lone surrogate and bytes that are not UTF-8 read as U+FFFD, the message says so, and a
    // string that is UTF-8 in that same message is still a view. strict refuses them.
    CHECK(_open("[\"\\ud800\", \"\xff\", \"caf\xc3\xa9\", \"\\ud800\\u0041\", \"\\udc00\\ud800\"]", &message));
    CHECK(message.replaced);
    cursor = json::root(&message);
    CHECK(json::read_array(&cursor));
    CHECK(json::next_element(&cursor) && json::read_string(&cursor, &value) && _equals(value, "\xef\xbf\xbd"));
    CHECK(json::next_element(&cursor) && json::read_string(&cursor, &value) && _equals(value, "\xef\xbf\xbd"));
    CHECK(json::next_element(&cursor) && json::read_string(&cursor, &value) && _equals(value, "caf\xc3\xa9") && _inside(message, value));
    CHECK(json::next_element(&cursor) && json::read_string(&cursor, &value) && _equals(value, "\xef\xbf\xbd"
                                                                                              "A"));
    CHECK(json::next_element(&cursor) && json::read_string(&cursor, &value) && _equals(value, "\xef\xbf\xbd\xef\xbf\xbd"));
    json::close(&message);

    json::options_t strict = {};
    strict.strict = true;
    _refused("strict: a lone surrogate", BYTES("[\"ab\\ud800\"]"), 4, "a lone surrogate \\ud800, which is not a character: refused by strict", strict);
    _refused("strict: bytes that are not UTF-8", BYTES("[\"ab\xff\"]"), 4, "byte 0xff in a string is not UTF-8: refused by strict", strict);
    _accepted("strict: a pair and UTF-8", "[\"\\ud83d\\ude00 caf\xc3\xa9 \xef\xbf\xbd\"]", strict); // a real U+FFFD is UTF-8
    // The open pass checks a string's UTF-8 at its end, as one run: a failure
    // found inside it first checks the bytes before it, so the first failure keeps its place.
    _refused("strict: not UTF-8 before a control character", BYTES("[\"a\xff\x01\"]"), 3, "byte 0xff in a string is not UTF-8: refused by strict", strict);
    _refused("strict: not UTF-8 before a bad escape", BYTES("[\"\xc3\xa9\xc0\\q\"]"), 4, "byte 0xc0 in a string is not UTF-8: refused by strict", strict);
    _refused("strict: not UTF-8 before a lone surrogate", BYTES("[\"\xed\xa0\x80\\ud800\"]"), 2, "byte 0xed in a string is not UTF-8: refused by strict", strict);
    _refused("strict: not UTF-8 in a string that never ends", BYTES("[\"ab\xe2\x82"), 4, "byte 0xe2 in a string is not UTF-8: refused by strict", strict);
    _refused("strict: a control character before bytes that are not UTF-8", BYTES("[\"a\x01\xff\"]"), 3, "a control character (byte 0x01)", strict);
    _refused("replacing: not UTF-8, then a control character", BYTES("[\"\xff\x01\"]"), 3, "a control character (byte 0x01)");
    // Every invalid byte of a long run is its own U+FFFD, valid sequences between them kept.
    CHECK(_open("[\"\xff\xc3\xa9\xff\xff"
                "abcdefgh\xe2\x82\xac\xc0\"]",
                &message));
    cursor = json::root(&message);
    CHECK(json::read_array(&cursor) && json::next_element(&cursor) && json::read_string(&cursor, &value) &&
          _equals(value, "\xef\xbf\xbd\xc3\xa9\xef\xbf\xbd\xef\xbf\xbd"
                         "abcdefgh\xe2\x82\xac\xef\xbf\xbd") &&
          message.replaced);
    json::close(&message);

    // A key that is not UTF-8 is replaced as a value is, and found by what it reads as.
    CHECK(_open("{\"\xff\": 7}", &message));
    cursor = json::root(&message);
    CHECK(json::read_object(&cursor) && json::find(&cursor, string("\xef\xbf\xbd")) && json::read_int32(&cursor, &number) && number == 7);
    json::close(&message);

    // read_enum: a discriminant, as stream-json's "type" is.
    static const char *const types[] = {"user", "assistant"};
    CHECK(_open("[\"assistant\", \"system\"]", &message));
    cursor = json::root(&message);
    uint32_t index = 77;
    CHECK(json::read_array(&cursor) && json::next_element(&cursor) && json::read_enum(&cursor, types, 2, &index) && index == 1);
    CHECK(json::next_element(&cursor) && !json::read_enum(&cursor, types, 2, &index) && index == 1);
    CHECK(strstr(message.failure.message, "expected one of \"user\", \"assistant\", got a string \"system\"") != nullptr);
    json::close(&message);
}

// ---- numbers ---------------------------------------------------------------------------------

// The root of `text` read by `read`; the message closed after.
template <typename T>
static bool _number(const char *text, bool (*read)(json::cursor_t *, T *), T *value)
{
    json::message_t message = {};
    if (!_open(text, &message))
    {
        return false;
    }
    json::cursor_t cursor = json::root(&message);
    bool read_ok = read(&cursor, value);
    json::close(&message);
    return read_ok;
}

static void test_numbers()
{
    int64_t wide = 0;
    uint64_t unsigned_wide = 0;
    int32_t narrow = 0;
    uint32_t unsigned_narrow = 0;
    CHECK(_number("-9223372036854775808", json::read_int64, &wide) && wide == INT64_MIN);
    CHECK(_number("9223372036854775807", json::read_int64, &wide) && wide == INT64_MAX);
    wide = 77;
    CHECK(!_number("9223372036854775808", json::read_int64, &wide) && wide == 77);
    CHECK(!_number("-9223372036854775809", json::read_int64, &wide) && wide == 77);
    CHECK(_number("9223372036854775808", json::read_uint64, &unsigned_wide) && unsigned_wide == 9223372036854775808ull);
    CHECK(_number("18446744073709551615", json::read_uint64, &unsigned_wide) && unsigned_wide == UINT64_MAX);
    CHECK(!_number("18446744073709551616", json::read_uint64, &unsigned_wide) && unsigned_wide == UINT64_MAX); // past 64 bits: refused, not wrapped
    CHECK(!_number("184467440737095516150", json::read_uint64, &unsigned_wide));
    CHECK(!_number("-1", json::read_uint64, &unsigned_wide));
    CHECK(_number("-0", json::read_uint64, &unsigned_wide) && unsigned_wide == 0);
    CHECK(_number("-0", json::read_int64, &wide) && wide == 0);
    CHECK(_number("2147483647", json::read_int32, &narrow) && narrow == INT32_MAX);
    CHECK(_number("-2147483648", json::read_int32, &narrow) && narrow == INT32_MIN);
    CHECK(!_number("2147483648", json::read_int32, &narrow) && narrow == INT32_MIN);
    CHECK(_number("4294967295", json::read_uint32, &unsigned_narrow) && unsigned_narrow == UINT32_MAX);
    CHECK(!_number("4294967296", json::read_uint32, &unsigned_narrow));
    CHECK(!_number("1.5", json::read_int32, &narrow));
    CHECK(!_number("1e3", json::read_int32, &narrow));
    CHECK(!_number("1E3", json::read_int64, &wide));
    CHECK(!_number("1.0", json::read_int64, &wide));

    // The words of each: the kind wanted, what was there.
    json::message_t message = {};
    CHECK(_open("[1.5, \"x\", 3000000000, {}]", &message));
    json::cursor_t root = json::root(&message);
    CHECK(json::read_array(&root));
    json::cursor_t cursor = root;
    CHECK(json::next_element(&cursor) && !json::read_int64(&cursor, &wide) && strstr(message.failure.message, "expected an int64, got the number 1.5"));
    json::close(&message);
    CHECK(_open("[\"x\", 3000000000, {}]", &message));
    cursor = json::root(&message);
    CHECK(json::read_array(&cursor) && json::next_element(&cursor) && !json::read_int64(&cursor, &wide) && strstr(message.failure.message, "expected an int64, got a string \"x\""));
    json::close(&message);
    CHECK(_open("[3000000000]", &message));
    cursor = json::root(&message);
    CHECK(json::read_array(&cursor) && json::next_element(&cursor) && !json::read_int32(&cursor, &narrow) && strstr(message.failure.message, "expected an int32, got 3000000000, which is out of its range"));
    json::close(&message);

    // Doubles, correctly rounded by core's one conversion.
    float64_t real = 0.0;
    CHECK(_number("0.1", json::read_float64, &real) && real == 0.1);
    CHECK(_number("2.2250738585072011e-308", json::read_float64, &real) && real == 2.2250738585072011e-308);
    CHECK(_number("4.9406564584124654e-324", json::read_float64, &real) && real == 4.9406564584124654e-324); // the smallest subnormal
    CHECK(_number("1.7976931348623157e308", json::read_float64, &real) && real == DBL_MAX);
    CHECK(_number("5", json::read_float64, &real) && real == 5.0); // an integer is a number
    CHECK(_number("-0", json::read_float64, &real) && real == 0.0 && signbit(real));
    CHECK(_number("1e-400", json::read_float64, &real) && real == 0.0); // under the smallest: 0
    real = 77.0;
    CHECK(!_number("1e400", json::read_float64, &real) && real == 77.0); // past the largest: refused, I-JSON's numbers are finite
    CHECK(!_number("-1e400", json::read_float64, &real) && real == 77.0);
    CHECK(!_number("1.7976931348623159e308", json::read_float64, &real)); // past DBL_MAX by more than half an ulp
    // A number longer than the stack's copy: converted from the message's arena, as exactly.
    CHECK(_number("0.1000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000", json::read_float64, &real) && real == 0.1);
    CHECK(_number("100000000000000000000000000000000000000000000000000000000000000000000000000000000e-80", json::read_float64, &real) && real == 1.0);

    // A float32 read once, never a double rounded again.
    float32_t single = 0.0f;
    CHECK(_number("1.0000000596046447753906250000001", json::read_float32, &single) && single == nextafterf(1.0f, 2.0f));
    CHECK(_number("0.1", json::read_float32, &single) && single == 0.1f);
    CHECK(_number("3.4028234663852886e38", json::read_float32, &single) && single == FLT_MAX);
    single = 7.0f;
    CHECK(!_number("1e39", json::read_float32, &single) && single == 7.0f);
    CHECK(!_number("3.4028236e38", json::read_float32, &single)); // past FLT_MAX by more than half an ulp
    CHECK(_number("1e-50", json::read_float32, &single) && single == 0.0f);

    // A number is not a string, nor a string a number.
    CHECK(!_number("\"1\"", json::read_float64, &real));
}

// ---- the cursor ------------------------------------------------------------------------------

static void test_cursor()
{
    // A walk, with peek naming each kind.
    json::message_t message = {};
    CHECK(_open("{\"a\": 1, \"b\": [true, false, null], \"c\": {\"d\": \"e\"}}", &message));
    json::cursor_t cursor = json::root(&message);
    CHECK(json::peek(&cursor) == json::kind_t::object);
    string_t key = {};
    int32_t number = 0;
    bool flag = false;
    string_t text = {};
    CHECK(json::read_object(&cursor) && json::peek(&cursor) == json::kind_t::none); // between members: no value ahead
    CHECK(json::next_key(&cursor, &key) && _equals(key, "a") && json::peek(&cursor) == json::kind_t::number && json::read_int32(&cursor, &number) && number == 1);
    CHECK(json::next_key(&cursor, &key) && _equals(key, "b") && json::peek(&cursor) == json::kind_t::array && json::read_array(&cursor));
    CHECK(json::next_element(&cursor) && json::peek(&cursor) == json::kind_t::boolean && json::read_bool(&cursor, &flag) && flag);
    CHECK(json::next_element(&cursor) && json::read_bool(&cursor, &flag) && !flag);
    CHECK(json::next_element(&cursor) && json::peek(&cursor) == json::kind_t::null && json::read_null(&cursor));
    CHECK(!json::next_element(&cursor) && !cursor.failed && cursor.depth == 1);
    CHECK(json::next_key(&cursor, &key) && _equals(key, "c") && json::read_object(&cursor));
    CHECK(json::next_key(&cursor, &key) && _equals(key, "d") && json::peek(&cursor) == json::kind_t::string && json::read_string(&cursor, &text) && _equals(text, "e"));
    CHECK(!json::next_key(&cursor, &key) && !json::next_key(&cursor, &key) && !cursor.failed && cursor.depth == 0);
    CHECK(json::peek(&cursor) == json::kind_t::none && !json::read_int32(&cursor, &number) && cursor.failed); // past the root: nothing ahead
    CHECK(strstr(message.failure.message, "no value ahead to read as an int32") != nullptr);
    json::close(&message);

    // A value nobody reads is passed by the next next_key or next_element, containers and all.
    CHECK(_open("{\"skip\": {\"x\": [1, {\"y\": \"}]\"}]}, \"also\": \"\\\"}\", \"last\": 3}", &message));
    cursor = json::root(&message);
    uint32_t keys = 0;
    CHECK(json::read_object(&cursor));
    while (json::next_key(&cursor, &key))
    {
        keys++;
    }
    CHECK(keys == 3 && !cursor.failed && cursor.depth == 0 && cursor.offset == message.length);
    json::close(&message);

    // Keys in any order, through checkpoints: a copy where the object begins finds each.
    CHECK(_open("{\"params\": {\"position\": {\"line\": 4, \"character\": 9}}, \"id\": 7, \"jsonrpc\": \"2.0\", \"method\": \"textDocument/hover\"}", &message));
    json::cursor_t object = json::root(&message);
    CHECK(json::read_object(&object));
    json::cursor_t at = object;
    CHECK(json::find(&at, string("method")) && json::read_string(&at, &text) && _equals(text, "textDocument/hover"));
    at = object;
    int64_t id = 0;
    CHECK(json::find(&at, string("id")) && json::read_int64(&at, &id) && id == 7);
    at = object;
    uint32_t line = 0;
    uint32_t character = 0;
    CHECK(json::find(&at, string("params")) && json::read_object(&at) && json::find(&at, string("position")) && json::read_object(&at));
    json::cursor_t position = at;
    CHECK(json::find(&at, string("character")) && json::read_uint32(&at, &character) && character == 9);
    CHECK(json::find(&position, string("line")) && json::read_uint32(&position, &line) && line == 4);
    CHECK(!message.failed);

    // A key that is not there is a lookup miss: the cursor latches with `missing`, the reads after
    // it keep their defaults, and nothing is recorded.
    at = object;
    int32_t size = 12;
    CHECK(!json::find(&at, string("nope")) && at.failed && at.missing && !json::read_int32(&at, &size) && size == 12);
    CHECK(!message.failed && message.failure.message[0] == 0);
    // ... and the object's other cursors read on.
    at = object;
    CHECK(json::find(&at, string("jsonrpc")) && json::read_string(&at, &text) && _equals(text, "2.0"));
    json::close(&message);

    // find searches from the cursor to the object's end: past the key it stands after, a key is
    // not found.
    CHECK(_open("{\"a\": 1, \"b\": 2}", &message));
    cursor = json::root(&message);
    CHECK(json::read_object(&cursor) && json::next_key(&cursor, &key) && json::next_key(&cursor, &key) && _equals(key, "b"));
    at = cursor;
    CHECK(!json::find(&at, string("a")) && at.missing);
    json::close(&message);

    // leave, skip, read_raw.
    CHECK(_open("[{\"x\": [1,  2], \"y\": 3}, \"after\", {\"z\" : [ 1 ] }]", &message));
    cursor = json::root(&message);
    CHECK(json::read_array(&cursor) && json::next_element(&cursor) && json::read_object(&cursor) && json::next_key(&cursor, &key) && json::leave(&cursor));
    CHECK(cursor.depth == 1 && json::next_element(&cursor) && json::read_string(&cursor, &text) && _equals(text, "after"));
    string_t raw = {};
    CHECK(json::next_element(&cursor) && json::read_raw(&cursor, &raw) && _equals(raw, "{\"z\" : [ 1 ] }"));
    CHECK(!json::next_element(&cursor) && cursor.depth == 0 && !cursor.failed);
    cursor = json::root(&message);
    CHECK(json::read_array(&cursor) && json::next_element(&cursor) && json::skip(&cursor) && json::next_element(&cursor) && json::read_string(&cursor, &text) && _equals(text, "after"));
    CHECK(json::leave(&cursor) && cursor.depth == 0 && cursor.offset == message.length);
    json::close(&message);

    // The latch: a failed read sticks; the message keeps the first failure's words, and a
    // checkpoint taken before reads on.
    CHECK(_open("{\"a\": \"text\", \"b\": 2}", &message));
    object = json::root(&message);
    CHECK(json::read_object(&object));
    at = object;
    number = 5;
    CHECK(json::find(&at, string("a")) && !json::read_int32(&at, &number) && number == 5 && at.failed && !at.missing);
    CHECK(!json::read_string(&at, &text)); // latched
    CHECK(message.failed && message.failure.offset == 6 && message.failure.line == 1 && message.failure.column == 7);
    CHECK(strstr(message.failure.message, "expected an int32, got a string \"text\"") != nullptr);
    json::cursor_t second = object;
    CHECK(json::find(&second, string("b")) && !json::read_bool(&second, &flag));
    CHECK(strstr(message.failure.message, "expected an int32") != nullptr); // the first one kept
    second = object;
    CHECK(json::find(&second, string("b")) && json::read_int32(&second, &number) && number == 2);
    json::close(&message);

    // Asked in the wrong place: a failure that says so, never a crash.
    CHECK(_open("{\"a\": [1]}", &message));
    cursor = json::root(&message);
    CHECK(!json::next_key(&cursor, &key) && strstr(message.failure.message, "next_key outside an object"));
    json::close(&message);
    CHECK(_open("{\"a\": [1]}", &message));
    cursor = json::root(&message);
    CHECK(json::read_object(&cursor) && !json::next_element(&cursor) && strstr(message.failure.message, "next_element outside an array"));
    json::close(&message);
    CHECK(_open("{\"a\": [1]}", &message));
    cursor = json::root(&message);
    CHECK(json::read_object(&cursor) && !json::read_int32(&cursor, &number) && strstr(message.failure.message, "no value ahead"));
    json::close(&message);
    CHECK(_open("[1]", &message));
    cursor = json::root(&message);
    CHECK(!json::leave(&cursor) && strstr(message.failure.message, "leave outside a container"));
    json::close(&message);
    CHECK(_open("[1]", &message));
    cursor = json::root(&message);
    CHECK(json::read_array(&cursor) && !json::find(&cursor, string("a")) && !cursor.missing && strstr(message.failure.message, "find outside an object"));
    json::close(&message);

    // Zero is valid: a cursor on no message, and a message never opened, read nothing.
    json::cursor_t nothing = {};
    CHECK(json::peek(&nothing) == json::kind_t::none && !json::read_int32(&nothing, &number) && !json::next_key(&nothing, &key));
    json::message_t never = {};
    json::cursor_t on_never = json::root(&never);
    CHECK(on_never.failed && !json::read_object(&on_never));
    CHECK(!never.failed); // a cursor that never had a message records nothing
}

// ---- a key twice -----------------------------------------------------------------------------

static void test_duplicates()
{
    // Valid JSON (RFC 8259: SHOULD be unique; JSONTestSuite's y_object_duplicated_key*), so it
    // opens, and a walk hands both to the app.
    json::message_t message = {};
    CHECK(_open("{\"a\":\"b\",\"a\":\"c\"}", &message)); // y_object_duplicated_key
    json::cursor_t cursor = json::root(&message);
    string_t key = {};
    string_t value = {};
    CHECK(json::read_object(&cursor) && json::next_key(&cursor, &key) && json::read_string(&cursor, &value) && _equals(value, "b"));
    CHECK(json::next_key(&cursor, &key) && _equals(key, "a") && json::read_string(&cursor, &value) && _equals(value, "c"));
    // ... but find chooses neither: the first-or-last disagreement between parsers is a hole.
    cursor = json::root(&message);
    CHECK(json::read_object(&cursor) && !json::find(&cursor, string("a")) && cursor.failed && !cursor.missing);
    CHECK(strstr(message.failure.message, "the key \"a\" is in the object twice: find chooses neither") != nullptr);
    CHECK(message.failure.offset == 9); // the second copy's quote
    json::close(&message);

    _accepted("y_object_duplicated_key_and_value", "{\"a\":\"b\",\"a\":\"b\"}");

    // The same key spelled two ways is the same key; other keys of that object are found.
    CHECK(_open("{\"a\": 1, \"b\": 2, \"\\u0061\": 3}", &message));
    json::cursor_t object = json::root(&message);
    CHECK(json::read_object(&object));
    json::cursor_t at = object;
    int32_t number = 0;
    CHECK(json::find(&at, string("b")) && json::read_int32(&at, &number) && number == 2);
    at = object;
    CHECK(!json::find(&at, string("a")) && !at.missing);
    json::close(&message);

    // A copy deeper down is another object's key.
    _accepted("a key again in a member", "{\"a\": {\"a\": 1}}");
    CHECK(_open("{\"a\": {\"a\": 1}}", &message));
    at = json::root(&message);
    CHECK(json::read_object(&at) && json::find(&at, string("a")) && json::read_object(&at) && json::find(&at, string("a")) && json::read_int32(&at, &number) && number == 1);
    json::close(&message);
}

// ---- JSONTestSuite's implementation-defined inputs: our policy, case by case --------------

// Each i_ file of nst/JSONTestSuite 1ef36fa01286 (test_parsing/), its bytes inline - the one
// statement of our policy where the RFC leaves one open. The sweep (pyco-json-tests <dir>) checks
// each file's bytes against its row, so these are the suite's own inputs and not a retyping.
//   string   opens with `replaced`; its first element, or the object's first key, reads as
//            `decoded`; strict refuses it
//   number   opens; no int64 reads it; float64 reads it (finite) or refuses it, as `float64_reads`
//   refused  open_text refuses it, at `offset`, in `words`
//   marked   a byte order mark: open_text refuses it in a message; the file opener skips the mark
//   nested   the 500 nested arrays: under the maximum, so it opens; its bytes made by a loop
enum class _defined_kind_t : uint32_t
{
    string = 0,
    number,
    refused,
    marked,
    nested,
};

struct _defined_t
{
    const char *name;
    _defined_kind_t kind;
    const char *text;
    size_t length;
    const char *decoded; // string: what it reads as
    bool float64_reads;  // number
    uint64_t offset;     // refused, marked: where
    const char *words;   // refused, marked: what
};

static const _defined_t DEFINED[] = {
    {"i_number_double_huge_neg_exp", _defined_kind_t::number, BYTES("[123.456e-789]"), nullptr, true, 0, nullptr},
    {"i_number_huge_exp", _defined_kind_t::number, BYTES("[0.4e00669999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999969999999006]"), nullptr, false, 0, nullptr},
    {"i_number_neg_int_huge_exp", _defined_kind_t::number, BYTES("[-1e+9999]"), nullptr, false, 0, nullptr},
    {"i_number_pos_double_huge_exp", _defined_kind_t::number, BYTES("[1.5e+9999]"), nullptr, false, 0, nullptr},
    {"i_number_real_neg_overflow", _defined_kind_t::number, BYTES("[-123123e100000]"), nullptr, false, 0, nullptr},
    {"i_number_real_pos_overflow", _defined_kind_t::number, BYTES("[123123e100000]"), nullptr, false, 0, nullptr},
    {"i_number_real_underflow", _defined_kind_t::number, BYTES("[123e-10000000]"), nullptr, true, 0, nullptr},
    {"i_number_too_big_neg_int", _defined_kind_t::number, BYTES("[-123123123123123123123123123123]"), nullptr, true, 0, nullptr},
    {"i_number_too_big_pos_int", _defined_kind_t::number, BYTES("[100000000000000000000]"), nullptr, true, 0, nullptr},
    {"i_number_very_big_negative_int", _defined_kind_t::number, BYTES("[-237462374673276894279832749832423479823246327846]"), nullptr, true, 0, nullptr},
    {"i_object_key_lone_2nd_surrogate", _defined_kind_t::string, BYTES("{\"\\uDFAA\":0}"), "\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_1st_surrogate_but_2nd_missing", _defined_kind_t::string, BYTES("[\"\\uDADA\"]"), "\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_1st_valid_surrogate_2nd_invalid", _defined_kind_t::string, BYTES("[\"\\uD888\\u1234\"]"), "\xef\xbf\xbd"
                                                                                                         "\xe1\x88\xb4",
     false, 0, nullptr},
    {"i_string_UTF-8_invalid_sequence", _defined_kind_t::string, BYTES("[\"\xe6\x97\xa5\xd1\x88\xfa\"]"), "\xe6\x97\xa5\xd1\x88\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_UTF8_surrogate_U+D800", _defined_kind_t::string, BYTES("[\"\xed\xa0\x80\"]"), "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_incomplete_surrogate_and_escape_valid", _defined_kind_t::string, BYTES("[\"\\uD800\\n\"]"), "\xef\xbf\xbd\n", false, 0, nullptr},
    {"i_string_incomplete_surrogate_pair", _defined_kind_t::string, BYTES("[\"\\uDd1ea\"]"), "\xef\xbf\xbd"
                                                                                             "a",
     false, 0, nullptr},
    {"i_string_incomplete_surrogates_escape_valid", _defined_kind_t::string, BYTES("[\"\\uD800\\uD800\\n\"]"), "\xef\xbf\xbd\xef\xbf\xbd\n", false, 0, nullptr},
    {"i_string_invalid_lonely_surrogate", _defined_kind_t::string, BYTES("[\"\\ud800\"]"), "\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_invalid_surrogate", _defined_kind_t::string, BYTES("[\"\\ud800abc\"]"), "\xef\xbf\xbd"
                                                                                       "abc",
     false, 0, nullptr},
    {"i_string_invalid_utf-8", _defined_kind_t::string, BYTES("[\"\xff\"]"), "\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_inverted_surrogates_U+1D11E", _defined_kind_t::string, BYTES("[\"\\uDd1e\\uD834\"]"), "\xef\xbf\xbd\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_iso_latin_1", _defined_kind_t::string, BYTES("[\"\xe9\"]"), "\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_lone_second_surrogate", _defined_kind_t::string, BYTES("[\"\\uDFAA\"]"), "\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_lone_utf8_continuation_byte", _defined_kind_t::string, BYTES("[\"\x81\"]"), "\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_not_in_unicode_range", _defined_kind_t::string, BYTES("[\"\xf4\xbf\xbf\xbf\"]"), "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_overlong_sequence_2_bytes", _defined_kind_t::string, BYTES("[\"\xc0\xaf\"]"), "\xef\xbf\xbd\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_overlong_sequence_6_bytes", _defined_kind_t::string, BYTES("[\"\xfc\x83\xbf\xbf\xbf\xbf\"]"), "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_overlong_sequence_6_bytes_null", _defined_kind_t::string, BYTES("[\"\xfc\x80\x80\x80\x80\x80\"]"), "\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_truncated-utf-8", _defined_kind_t::string, BYTES("[\"\xe0\xff\"]"), "\xef\xbf\xbd\xef\xbf\xbd", false, 0, nullptr},
    {"i_string_UTF-16LE_with_BOM", _defined_kind_t::refused, BYTES("\xff\xfe[\x00\"\x00\xe9\x00\"\x00]\x00"), nullptr, false, 0, "UTF-16 or UTF-32"},
    {"i_string_utf16BE_no_BOM", _defined_kind_t::refused, BYTES("\x00[\x00\"\x00\xe9\x00\"\x00]"), nullptr, false, 0, "expected a value, got byte 0x00"},
    {"i_string_utf16LE_no_BOM", _defined_kind_t::refused, BYTES("[\x00\"\x00\xe9\x00\"\x00]\x00"), nullptr, false, 1, "expected a value, got byte 0x00"},
    {"i_structure_UTF-8_BOM_empty_object", _defined_kind_t::marked, BYTES("\xef\xbb\xbf{}"), nullptr, false, 0, "a byte order mark"},
    {"i_structure_500_nested_arrays", _defined_kind_t::nested, nullptr, 0, nullptr, false, 0, nullptr},
};

// The bytes of a row: inline, or for the nested arrays made here into `made`, which the caller frees.
static const char *_defined_bytes(const _defined_t &input, size_t *length, list_t<char> *made)
{
    if (input.kind != _defined_kind_t::nested)
    {
        *length = input.length;
        return input.text;
    }
    list_init(made, g_allocator);
    for (uint32_t level = 0; level < 500; level++)
    {
        list_push(made, '[');
    }
    for (uint32_t level = 0; level < 500; level++)
    {
        list_push(made, ']');
    }
    *length = made->length;
    return made->data;
}

static void _check_defined(const _defined_t &input)
{
    json::options_t strict = {};
    strict.strict = true;
    list_t<char> made = {};
    size_t length = 0;
    const char *text = _defined_bytes(input, &length, &made);
    json::message_t message = {};
    bool opened = json::open_text(g_allocator, text, length, &message);
    switch (input.kind)
    {
    case _defined_kind_t::string:
    {
        string_t value = {};
        CHECK_ROW(input.name, opened && message.replaced);
        CHECK_ROW(input.name, _first_string(message, &value) && _equals(value, input.decoded));
        json::message_t refused = {};
        CHECK_ROW(input.name, !json::open_text(g_allocator, text, length, &refused, strict) && strstr(refused.failure.message, "refused by strict"));
        json::close(&refused);
        break;
    }
    case _defined_kind_t::number:
    {
        json::cursor_t cursor = json::root(&message);
        float64_t real = 77.0;
        CHECK_ROW(input.name, opened && json::read_array(&cursor) && json::next_element(&cursor));
        json::cursor_t as_integer = cursor;
        int64_t integer = 0;
        CHECK_ROW(input.name, !json::read_int64(&as_integer, &integer));
        CHECK_ROW(input.name, json::read_float64(&cursor, &real) == input.float64_reads);
        CHECK_ROW(input.name, input.float64_reads ? isfinite(real) : real == 77.0);
        break;
    }
    case _defined_kind_t::refused:
    case _defined_kind_t::marked:
        CHECK_ROW(input.name, !opened && message.failure.offset == input.offset && strstr(message.failure.message, input.words));
        break;
    case _defined_kind_t::nested:
        CHECK_ROW(input.name, opened);
        break;
    }
    json::close(&message);
    list_free(&made);
}

static void test_implementation_defined()
{
    for (uint32_t row = 0; row < PYCO_COUNT_OF(DEFINED); row++)
    {
        _check_defined(DEFINED[row]);
    }
    CHECK(PYCO_COUNT_OF(DEFINED) == 35); // every i_ file of the suite
}

// ---- the writer ------------------------------------------------------------------------------

// What the writer finished is `wanted`, 0-terminated.
static bool _written_as(json::writer_t *writer, const char *wanted)
{
    string_t text = {};
    bool finished = json::finish(writer, &text);
    bool equal = finished && _equals(text, wanted) && text.data[text.length] == 0;
    if (!equal)
    {
        printf("      wrote %.*s (failed %d: %s)\n", finished ? (int)text.length : 0, finished ? text.data : "", writer->failed, writer->failure ? writer->failure : "");
    }
    return equal;
}

static void test_writer()
{
    // An LSP request, compact: the punctuation is the writer's.
    json::writer_t writer = {};
    json::init(g_allocator, &writer);
    json::begin_object(&writer);
    json::write_key(&writer, string("jsonrpc"));
    json::write_string(&writer, string("2.0"));
    json::write_key(&writer, string("id"));
    json::write_int64(&writer, 7);
    json::write_key(&writer, string("method"));
    json::write_string(&writer, string("textDocument/hover"));
    json::write_key(&writer, string("params"));
    json::begin_object(&writer);
    json::write_key(&writer, string("position"));
    json::begin_object(&writer);
    json::write_key(&writer, string("line"));
    json::write_uint64(&writer, 4);
    json::write_key(&writer, string("character"));
    json::write_uint64(&writer, 9);
    json::end_object(&writer);
    json::end_object(&writer);
    json::end_object(&writer);
    CHECK(_written_as(&writer, "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"textDocument/hover\",\"params\":{\"position\":{\"line\":4,\"character\":9}}}"));

    // reset: a new message in the same buffer.
    json::reset(&writer);
    json::write_int64(&writer, -5);
    CHECK(_written_as(&writer, "-5")); // any value may be the root
    json::reset(&writer);
    json::begin_array(&writer);
    json::begin_object(&writer);
    json::end_object(&writer);
    json::begin_array(&writer);
    json::end_array(&writer);
    json::write_bool(&writer, true);
    json::write_bool(&writer, false);
    json::write_null(&writer);
    json::end_array(&writer);
    CHECK(_written_as(&writer, "[{},[],true,false,null]"));

    // Strings: `"`, `\` and the control characters escaped, the short forms where JSON has one,
    // \u00xx in lower case otherwise; '/', DEL and everything past ASCII as they are.
    json::reset(&writer);
    json::write_string(&writer, string("\"\\/\b\f\n\r\t\x01\x1f\x7f caf\xc3\xa9 \xf0\x9f\x98\x80"));
    CHECK(_written_as(&writer, "\"\\\"\\\\/\\b\\f\\n\\r\\t\\u0001\\u001f\x7f caf\xc3\xa9 \xf0\x9f\x98\x80\""));
    CHECK(!writer.replaced);
    for (uint32_t byte = 0; byte < 0x20; byte++)
    {
        json::reset(&writer);
        char one = (char)byte;
        json::write_string(&writer, string_t{&one, 1});
        char wanted[16];
        const char *short_form = byte == '\b' ? "\\b" : byte == '\f' ? "\\f"
                                                    : byte == '\n'   ? "\\n"
                                                    : byte == '\r'   ? "\\r"
                                                    : byte == '\t'   ? "\\t"
                                                                     : nullptr;
        if (short_form)
        {
            snprintf(wanted, sizeof(wanted), "\"%s\"", short_form);
        }
        else
        {
            snprintf(wanted, sizeof(wanted), "\"\\u%04x\"", byte);
        }
        CHECK(_written_as(&writer, wanted));
    }
    // Bytes that are not UTF-8 are written as U+FFFD - a peer refuses a whole message over one.
    json::reset(&writer);
    json::write_string(&writer, string("a\xffz\xc0\xaf"));
    CHECK(_written_as(&writer, "\"a\xef\xbf\xbdz\xef\xbf\xbd\xef\xbf\xbd\"") && writer.replaced);
    json::reset(&writer);
    CHECK(!writer.replaced);
    json::begin_object(&writer);
    json::write_key(&writer, string("a\"b\n"));
    json::write_null(&writer);
    json::end_object(&writer);
    CHECK(_written_as(&writer, "{\"a\\\"b\\n\":null}")); // a key is a string

    // Numbers: integers exact, floats the text that reads back to them.
    json::reset(&writer);
    json::begin_array(&writer);
    json::write_int64(&writer, INT64_MIN);
    json::write_int64(&writer, INT64_MAX);
    json::write_uint64(&writer, UINT64_MAX);
    json::write_float64(&writer, 0.1);
    json::write_float64(&writer, -0.0);
    json::write_float64(&writer, 1e100);
    json::write_float64(&writer, DBL_MAX);
    json::write_float64(&writer, 4.9406564584124654e-324);
    json::write_float32(&writer, 0.1f);
    json::write_float32(&writer, FLT_MAX);
    json::write_float64(&writer, 3.0);
    json::end_array(&writer);
    CHECK(_written_as(&writer, "[-9223372036854775808,9223372036854775807,18446744073709551615,0.1,-0,1e+100,1.7976931348623157e+308,5e-324,0.1,3.4028235e+38,3]"));

    // A float that is not finite latches the writer: never `null`, which would change the data.
    json::reset(&writer);
    json::begin_array(&writer);
    json::write_int64(&writer, 1);
    json::write_float64(&writer, NAN);
    uint32_t written = writer.bytes.length;
    json::write_int64(&writer, 2);
    json::end_array(&writer);
    string_t text = {};
    CHECK(writer.failed && strstr(writer.failure, "not finite") && writer.bytes.length == written && !json::finish(&writer, &text));
    // ... and finish refuses it even when the value it latched after was whole.
    json::reset(&writer);
    json::write_int64(&writer, 1);
    json::write_float64(&writer, INFINITY);
    CHECK(writer.failed && writer.bytes.length == 1 && !json::finish(&writer, &text));
    json::reset(&writer);
    CHECK(!writer.failed && writer.failure == nullptr);
    json::write_float32(&writer, -INFINITY);
    CHECK(writer.failed && strstr(writer.failure, "a float32 that is not finite") && !json::finish(&writer, &text));

    // write_raw: opened first, its tokens as they are - escapes, a lone surrogate's among them -
    // and the white space between them dropped, so a compact message stays one line.
    json::reset(&writer);
    json::begin_object(&writer);
    json::write_key(&writer, string("schema"));
    json::write_raw(&writer, string("{\"type\" : \"object\",\n  \"properties\": { \"a b\": [ 1 , \"\\u00e9\\ud800\" ] } }"));
    json::write_key(&writer, string("after"));
    json::write_raw(&writer, string("  5 "));
    json::end_object(&writer);
    CHECK(_written_as(&writer, "{\"schema\":{\"type\":\"object\",\"properties\":{\"a b\":[1,\"\\u00e9\\ud800\"]}},\"after\":5}"));
    CHECK(!writer.replaced);
    json::reset(&writer);
    json::write_raw(&writer, string("[\"a\xff\"]"));
    CHECK(_written_as(&writer, "[\"a\xef\xbf\xbd\"]") && writer.replaced);
    json::reset(&writer);
    json::begin_array(&writer);
    json::write_raw(&writer, string("[1,]"));
    CHECK(writer.failed && strstr(writer.failure, "not one JSON value") && !json::finish(&writer, &text));

    // Indented: `indent` spaces a level, an empty container on one line.
    json::destroy(&writer);
    json::writer_options_t spaced = {};
    spaced.indent = 2;
    json::init(g_allocator, &writer, spaced);
    json::begin_object(&writer);
    json::write_key(&writer, string("a"));
    json::write_int64(&writer, 1);
    json::write_key(&writer, string("b"));
    json::begin_array(&writer);
    json::write_int64(&writer, 1);
    json::write_int64(&writer, 2);
    json::end_array(&writer);
    json::write_key(&writer, string("c"));
    json::begin_object(&writer);
    json::end_object(&writer);
    json::end_object(&writer);
    CHECK(_written_as(&writer, "{\n  \"a\": 1,\n  \"b\": [\n    1,\n    2\n  ],\n  \"c\": {}\n}"));
    json::destroy(&writer);

    // Zero is valid: a writer never initialised writes on the default allocator.
    json::writer_t zero = {};
    json::write_float32(&zero, 2.5f);
    CHECK(_written_as(&zero, "2.5"));
    json::destroy(&zero);
}

// The caller's bugs: an assert with the failure's words, and the latch when the handler returns.
struct _asserts_t
{
    uint32_t count;
    const char *last;
};

static void _count_assert(void *user_data, const char *expression, const char *file, int32_t line)
{
    PYCO_UNUSED(file);
    PYCO_UNUSED(line);
    _asserts_t *asserts = (_asserts_t *)user_data;
    asserts->count++;
    asserts->last = expression;
}

static void test_writer_misuse()
{
    _asserts_t asserts = {};
    set_assert_handler(_count_assert, &asserts);
    json::writer_t writer = {};
    json::init(g_allocator, &writer);
    string_t text = {};

    json::begin_object(&writer);
    json::write_int64(&writer, 1);
    CHECK(asserts.count == 1 && writer.failed && strstr(writer.failure, "a value where a key is due") && writer.failure == asserts.last);
    uint32_t written = writer.bytes.length;
    json::write_key(&writer, string("late"));
    json::end_object(&writer);
    CHECK(writer.bytes.length == written && asserts.count == 1 && !json::finish(&writer, &text)); // latched: nothing more, and no second assert

    json::reset(&writer);
    json::begin_array(&writer);
    json::write_key(&writer, string("k"));
    CHECK(asserts.count == 2 && strstr(writer.failure, "write_key outside an object"));
    json::reset(&writer);
    json::begin_object(&writer);
    json::end_array(&writer);
    CHECK(asserts.count == 3 && strstr(writer.failure, "end_array where no array is open"));
    json::reset(&writer);
    json::begin_object(&writer);
    json::write_key(&writer, string("k"));
    json::end_object(&writer);
    CHECK(asserts.count == 4 && strstr(writer.failure, "end_object after a key whose value was never written"));
    json::reset(&writer);
    json::begin_object(&writer);
    json::write_key(&writer, string("a"));
    json::write_key(&writer, string("b"));
    CHECK(asserts.count == 5 && strstr(writer.failure, "a key where the last key's value is due"));
    json::reset(&writer);
    json::write_null(&writer);
    json::write_null(&writer);
    CHECK(asserts.count == 6 && strstr(writer.failure, "a second value at the root"));
    json::reset(&writer);
    json::begin_array(&writer);
    CHECK(!json::finish(&writer, &text) && asserts.count == 7 && strstr(writer.failure, "finish before the message's value is whole"));
    json::reset(&writer);
    CHECK(!json::finish(&writer, &text) && asserts.count == 8); // nothing written at all
    json::reset(&writer);
    json::end_object(&writer);
    CHECK(asserts.count == 9 && strstr(writer.failure, "end_object where no object is open"));

    // Nesting: MAXIMUM_DEPTH levels write and open; one more latches - a data limit, no assert.
    json::reset(&writer);
    for (uint32_t level = 0; level < json::MAXIMUM_DEPTH; level++)
    {
        json::begin_array(&writer);
    }
    for (uint32_t level = 0; level < json::MAXIMUM_DEPTH; level++)
    {
        json::end_array(&writer);
    }
    CHECK(json::finish(&writer, &text));
    json::message_t message = {};
    CHECK(json::open_text(g_allocator, text.data, text.length, &message));
    json::close(&message);
    json::reset(&writer);
    for (uint32_t level = 0; level <= json::MAXIMUM_DEPTH; level++)
    {
        json::begin_array(&writer);
    }
    CHECK(writer.failed && strstr(writer.failure, "nesting deeper") && asserts.count == 9);
    // ... and raw text that would take the message past it, the same.
    json::reset(&writer);
    for (uint32_t level = 0; level < json::MAXIMUM_DEPTH; level++)
    {
        json::begin_array(&writer);
    }
    json::write_raw(&writer, string("1"));
    CHECK(!writer.failed);
    json::write_raw(&writer, string("[]"));
    CHECK(writer.failed && strstr(writer.failure, "nesting deeper"));
    json::reset(&writer);
    for (uint32_t level = 0; level + 1 < json::MAXIMUM_DEPTH; level++)
    {
        json::begin_array(&writer);
    }
    json::write_raw(&writer, string("[[]]"));
    CHECK(writer.failed && strstr(writer.failure, "nesting deeper")); // two levels where one is left
    json::reset(&writer);
    json::write_raw(&writer, string("[1,]"));
    CHECK(writer.failed && strstr(writer.failure, "not one JSON value")); // not JSON at all

    json::destroy(&writer);
    set_assert_handler(nullptr, nullptr);
}

// Written, then read back: every kind, nested, compact and indented, from a seeded generator the
// reader replays. What the writer finishes, the reader opens and reads as what was written.
struct _random_t
{
    uint64_t state;
};

static uint64_t _random(_random_t *random)
{
    random->state = random->state * 6364136223846793005ull + 1442695040888963407ull;
    return random->state;
}

static uint32_t _below(_random_t *random, uint32_t bound)
{
    return (uint32_t)((_random(random) >> 33) % bound);
}

// What a generated document may hold beyond small values. The round trip's hold none of it; the
// fuzz's hold the rare long string (with bytes that are not UTF-8, for the fast scan), the rare long
// number (for the digit bound) and the rare deep nest (past the bit stacks' first word).
struct _shape_t
{
    uint32_t long_text_one_in;   // a string of 1 to 64 KiB, one in this many; 0: never
    uint32_t long_number_one_in; // a number of 10^4 to 10^5 digits, one in this many; 0: never
    uint32_t deep_one_in;        // at the root, 65 to 130 nested arrays, one in this many; 0: never
};

static const _shape_t SMALL = {};

static const char *const PIECES[] = {"a", "key", " ", "\"", "\\", "/", "\n", "\t", "\x01", "\x1f", "\x7f", "caf\xc3\xa9", "\xf0\x9f\x98\x80", "\xef\xbf\xbd", "\\u0041"};
// Bytes no UTF-8 sequence holds wherever a piece puts them: each one reads back as U+FFFD, written so.
static const char BROKEN[] = {(char)0x80, (char)0xff, (char)0xc0};

static void _append(list_t<char> *list, const char *bytes, size_t length)
{
    for (size_t index = 0; index < length; index++)
    {
        list_push(list, bytes[index]);
    }
}

// A random text in `text`, and in `expected` what it reads back as.
static void _random_text(_random_t *random, const _shape_t &shape, list_t<char> *text, list_t<char> *expected)
{
    list_clear(text);
    list_clear(expected);
    if (shape.long_text_one_in && _below(random, shape.long_text_one_in) == 0)
    {
        uint32_t target = 1024 + _below(random, 63 * 1024);
        while (text->length < target)
        {
            uint32_t choice = _below(random, 16);
            if (choice == 0)
            {
                char broken = BROKEN[_below(random, PYCO_COUNT_OF(BROKEN))];
                list_push(text, broken);
                _append(expected, "\xef\xbf\xbd", 3);
            }
            else if (choice < 9)
            {
                uint32_t run = 1 + _below(random, 40); // ASCII runs, so the scan's eight-at-a-time words are taken
                for (uint32_t index = 0; index < run; index++)
                {
                    list_push(text, 'a');
                    list_push(expected, 'a');
                }
            }
            else
            {
                const char *piece = PIECES[_below(random, PYCO_COUNT_OF(PIECES))];
                _append(text, piece, strlen(piece));
                _append(expected, piece, strlen(piece));
            }
        }
        return;
    }
    uint32_t pieces = _below(random, 6);
    for (uint32_t piece_index = 0; piece_index < pieces; piece_index++)
    {
        const char *piece = PIECES[_below(random, PYCO_COUNT_OF(PIECES))];
        _append(text, piece, strlen(piece));
        _append(expected, piece, strlen(piece));
    }
}

// A long number's text: a digit not zero, a point, 10^4 to 10^5 digits, an exponent that keeps it
// finite. 0-terminated past its length.
static void _random_long_number(_random_t *random, list_t<char> *text)
{
    list_clear(text);
    uint32_t digits = 10000 + _below(random, 90000);
    list_push(text, (char)('1' + _below(random, 9)));
    list_push(text, '.');
    for (uint32_t digit = 0; digit < digits; digit++)
    {
        list_push(text, (char)('0' + _below(random, 10)));
    }
    char exponent[16];
    int length = snprintf(exponent, sizeof(exponent), "e%d", (int)_below(random, 601) - 300);
    _append(text, exponent, (size_t)length);
    list_push(text, '\0');
    text->length--;
}

// One value: written when `writer` is given, read and compared when `cursor` is. False at the
// first value read that is not the one written.
static bool _replay(_random_t *random, const _shape_t &shape, json::writer_t *writer, json::cursor_t *cursor, uint32_t depth)
{
    if (depth == 0 && shape.deep_one_in && _below(random, shape.deep_one_in) == 0)
    {
        // Objects and arrays mixed: a level's bit set or cleared in the wrong word of the bit stacks
        // shows only when the levels it lands on differ.
        bool objects[160];
        uint32_t levels = 65 + _below(random, 66);
        for (uint32_t level = 0; level < levels; level++)
        {
            objects[level] = _below(random, 2) == 1;
            string_t key = {};
            if (writer)
            {
                if (objects[level])
                {
                    json::begin_object(writer);
                    json::write_key(writer, string("k"));
                }
                else
                {
                    json::begin_array(writer);
                }
            }
            else if (objects[level] ? !(json::read_object(cursor) && json::next_key(cursor, &key) && _equals(key, "k")) : !(json::read_array(cursor) && json::next_element(cursor)))
            {
                return false;
            }
        }
        int64_t back = 0;
        if (writer)
        {
            json::write_int64(writer, levels);
        }
        else if (!json::read_int64(cursor, &back) || back != levels)
        {
            return false;
        }
        for (uint32_t level = levels; level > 0; level--)
        {
            string_t none = {};
            if (writer)
            {
                if (objects[level - 1])
                {
                    json::end_object(writer);
                }
                else
                {
                    json::end_array(writer);
                }
            }
            else if ((objects[level - 1] ? json::next_key(cursor, &none) : json::next_element(cursor)) || cursor->failed)
            {
                return false;
            }
        }
        return true;
    }
    if (shape.long_number_one_in && _below(random, shape.long_number_one_in) == 0)
    {
        list_t<char> number = {};
        list_init(&number, g_allocator);
        _random_long_number(random, &number);
        bool right = true;
        if (writer)
        {
            json::write_raw(writer, string_t{number.data, number.length});
        }
        else
        {
            float64_t back = 0.0;
            float64_t platform = strtod(number.data, nullptr); // the oracle: the platform's own strtod, unbounded
            right = json::read_float64(cursor, &back) && memcmp(&back, &platform, sizeof(back)) == 0;
        }
        list_free(&number);
        return right;
    }
    uint32_t kind = _below(random, depth < 4 ? 9 : 7);
    switch (kind)
    {
    case 0:
    {
        int64_t value = (int64_t)_random(random);
        int64_t back = 0;
        return writer ? (json::write_int64(writer, value), true) : json::read_int64(cursor, &back) && back == value;
    }
    case 1:
    {
        uint64_t value = _random(random);
        uint64_t back = 0;
        return writer ? (json::write_uint64(writer, value), true) : json::read_uint64(cursor, &back) && back == value;
    }
    case 2:
    {
        uint64_t bits = _random(random);
        float64_t value = 0.0;
        memcpy(&value, &bits, sizeof(value));
        if (!isfinite(value))
        {
            value = 0.5;
        }
        float64_t back = 0.0;
        return writer ? (json::write_float64(writer, value), true) : json::read_float64(cursor, &back) && back == value;
    }
    case 3:
    {
        uint32_t bits = (uint32_t)(_random(random) >> 32);
        float32_t value = 0.0f;
        memcpy(&value, &bits, sizeof(value));
        if (!isfinite(value))
        {
            value = 0.25f;
        }
        float32_t back = 0.0f;
        return writer ? (json::write_float32(writer, value), true) : json::read_float32(cursor, &back) && back == value;
    }
    case 4:
    {
        list_t<char> text = {};
        list_t<char> expected = {};
        list_init(&text, g_allocator);
        list_init(&expected, g_allocator);
        _random_text(random, shape, &text, &expected);
        string_t back = {};
        bool right = true;
        if (writer)
        {
            json::write_string(writer, string_t{text.data, text.length});
        }
        else
        {
            right = json::read_string(cursor, &back) && string_equals(back, string_t{expected.data, expected.length});
        }
        list_free(&text);
        list_free(&expected);
        return right;
    }
    case 5:
    {
        bool value = _below(random, 2) == 1;
        bool back = false;
        return writer ? (json::write_bool(writer, value), true) : json::read_bool(cursor, &back) && back == value;
    }
    case 6:
        return writer ? (json::write_null(writer), true) : json::read_null(cursor);
    case 7:
    {
        uint32_t members = _below(random, 5);
        if (writer)
        {
            json::begin_object(writer);
        }
        else if (!json::read_object(cursor))
        {
            return false;
        }
        for (uint32_t member = 0; member < members; member++)
        {
            list_t<char> key = {};
            list_t<char> expected = {};
            list_init(&key, g_allocator);
            list_init(&expected, g_allocator);
            _random_text(random, shape, &key, &expected);
            string_t back = {};
            bool right = true;
            if (writer)
            {
                json::write_key(writer, string_t{key.data, key.length});
            }
            else
            {
                right = json::next_key(cursor, &back) && string_equals(back, string_t{expected.data, expected.length});
            }
            list_free(&key);
            list_free(&expected);
            if (!right || !_replay(random, shape, writer, cursor, depth + 1))
            {
                return false;
            }
        }
        if (writer)
        {
            json::end_object(writer);
            return true;
        }
        string_t none = {};
        return !json::next_key(cursor, &none) && !cursor->failed;
    }
    default:
    {
        uint32_t elements = _below(random, 5);
        if (writer)
        {
            json::begin_array(writer);
        }
        else if (!json::read_array(cursor))
        {
            return false;
        }
        for (uint32_t element = 0; element < elements; element++)
        {
            if (!writer && !json::next_element(cursor))
            {
                return false;
            }
            if (!_replay(random, shape, writer, cursor, depth + 1))
            {
                return false;
            }
        }
        if (writer)
        {
            json::end_array(writer);
            return true;
        }
        return !json::next_element(cursor) && !cursor->failed;
    }
    }
}

static void test_writer_round_trip()
{
    uint32_t failures = 0;
    for (uint32_t seed = 1; seed <= 400; seed++)
    {
        json::writer_options_t options = {};
        options.indent = seed % 2 ? 0 : 4;
        json::writer_t writer = {};
        json::init(g_allocator, &writer, options);
        _random_t random = {seed};
        _replay(&random, SMALL, &writer, nullptr, 0);
        string_t text = {};
        json::message_t message = {};
        bool finished = json::finish(&writer, &text);
        bool opened = finished && json::open_text(g_allocator, text.data, text.length, &message);
        bool compact = options.indent != 0 || !finished || memchr(text.data, '\n', text.length) == nullptr; // a compact message is one line
        json::cursor_t cursor = json::root(&message);
        random = {seed};
        bool read_back = opened && _replay(&random, SMALL, nullptr, &cursor, 0);
        if (!read_back || !compact || writer.replaced || message.replaced)
        {
            failures++;
            if (failures <= 3)
            {
                printf("      seed %u: finished %d opened %d read back %d compact %d (%s)\n", seed, finished, opened, read_back, compact, message.failure.message);
            }
        }
        json::close(&message);
        json::destroy(&writer);
    }
    CHECK(failures == 0);
}

// ---- the framer ------------------------------------------------------------------------------

// Every take until none, the messages copied out - a span lives only until the next feed or take.
struct _taken_list_t
{
    char text[8192];
    uint32_t used;
    uint32_t starts[64];
    uint32_t lengths[64];
    uint32_t count;
    uint32_t dropped;
    uint32_t failed;
};

static void _take_all(json::framer_t *framer, _taken_list_t *list)
{
    string_t message = {};
    for (;;)
    {
        json::taken_t taken = json::take(framer, &message);
        if (taken == json::taken_t::none)
        {
            return;
        }
        if (taken == json::taken_t::failed)
        {
            list->failed++;
            return;
        }
        if (taken == json::taken_t::dropped)
        {
            list->dropped++;
            continue;
        }
        if (list->count < PYCO_COUNT_OF(list->starts) && list->used + message.length <= sizeof(list->text))
        {
            memcpy(list->text + list->used, message.data, message.length);
            list->starts[list->count] = list->used;
            list->lengths[list->count] = message.length;
            list->used += message.length;
            list->count++;
        }
    }
}

static bool _taken_is(const _taken_list_t &list, uint32_t index, const char *wanted)
{
    return index < list.count && string_equals(string_t{list.text + list.starts[index], list.lengths[index]}, string(wanted));
}

// The stream fed in pieces of `piece` bytes, every take made after each feed.
static void _feed_in_pieces(json::framer_t *framer, const char *stream, size_t length, size_t piece, _taken_list_t *list)
{
    for (size_t offset = 0; offset < length; offset += piece)
    {
        json::feed(framer, stream + offset, minimum(piece, length - offset));
        _take_all(framer, list);
    }
}

// **A refused room is the writer's and the framer's latch**: every allocation of each refused in turn. The
// writer's message is never handed out - `finish` false, `failed`, the failure saying the room was refused - and the
// framer's feed answers false the same way, its stream failed; nothing is left once each is destroyed. JSON's failures
// are the app's to log, and these are no different: error() is not said.
static void test_refusals()
{
    char words[600];
    memset(words, 'w', sizeof(words));
    uint32_t refusals = 0;
    bool held = false;
    bool each_latched = true;
    bool each_freed = true;
    for (uint64_t call = 1; call <= 32 && !held; call++)
    {
        refusing_allocator_t state = {.backing = g_allocator};
        allocator_t refusing = refusing_allocator(&state);
        json::writer_t writer = {};
        json::init(&refusing, &writer);
        state.refuse_call = state.calls + call;
        json::begin_object(&writer);
        json::write_key(&writer, string("words"));
        json::write_string(&writer, {words, (uint32_t)sizeof(words)});
        json::write_key(&writer, string("n"));
        json::write_int64(&writer, 7);
        json::end_object(&writer);
        string_t text = {};
        bool finished = json::finish(&writer, &text);
        bool refused = state.refused > 0;
        state.refuse_call = 0;
        if (!refused)
        {
            held = finished && text.length > sizeof(words) && text.data[text.length] == 0;
        }
        else
        {
            refusals++;
            each_latched = each_latched && !finished && writer.failed && writer.failure && strstr(writer.failure, "refused") != nullptr;
        }
        json::destroy(&writer);
        each_freed = each_freed && state.blocks == 0;
    }
    printf("a message written: %u allocation(s) refused in turn, each latched and never handed out\n", refusals);
    CHECK(held && refusals > 0 && each_latched && each_freed);

    // the framer: a message fed in three pieces, every allocation refused in turn
    char message[1200];
    int written = snprintf(message, sizeof(message), "{\"words\": \"%.*s\"}\n", (int)sizeof(words), words);
    uint32_t framer_refusals = 0;
    bool framer_held = false;
    bool each_failed = true;
    for (uint64_t call = 1; call <= 32 && !framer_held; call++)
    {
        refusing_allocator_t state = {.backing = g_allocator};
        allocator_t refusing = refusing_allocator(&state);
        json::framer_t framer = {};
        json::init(&refusing, &framer);
        state.refuse_call = state.calls + call;
        uint32_t third = (uint32_t)written / 3;
        bool fed = json::feed(&framer, message, third) && json::feed(&framer, message + third, third) && json::feed(&framer, message + 2 * third, (size_t)written - 2 * third);
        bool refused = state.refused > 0;
        state.refuse_call = 0;
        if (!refused)
        {
            string_t taken = {};
            framer_held = fed && json::take(&framer, &taken) == json::taken_t::message && taken.length > sizeof(words);
        }
        else
        {
            framer_refusals++;
            each_failed = each_failed && !fed && framer.failed && framer.failure && strstr(framer.failure, "refused") != nullptr;
        }
        json::destroy(&framer);
        each_freed = each_freed && state.blocks == 0;
    }
    printf("a message fed in pieces: %u allocation(s) refused in turn, each the stream failed\n", framer_refusals);
    CHECK(framer_held && framer_refusals > 0 && each_failed && each_freed);
}

// **A cursor's read into a refused room fails the cursor, said**: a string decoded into the message's
// arena, a long number's text there, and read_text's copy on the caller's allocator - each a size the message's bytes
// gave - refused: the read false, the cursor failed, the message's failure saying the room was refused, the value as
// it was. Main wrote each at null. Each escaped string is past the arena's block (16 KiB), so its room is a block of its
// own; with room, the same read whole.
static const uint32_t _LONG_STRING_BYTES = 20000;

// `"aaa...a\n"` (an escape, so decoded), as a value or as a key of an object.
static char *_long_escaped(bool key)
{
    char *text = (char *)allocate(g_allocator, _LONG_STRING_BYTES + 32, 1);
    uint32_t at = 0;
    if (key)
    {
        text[at++] = '{';
    }
    text[at++] = '"';
    memset(text + at, 'a', _LONG_STRING_BYTES);
    at += _LONG_STRING_BYTES;
    memcpy(text + at, "\\n\"", 3);
    at += 3;
    if (key)
    {
        memcpy(text + at, ": 1}", 4);
        at += 4;
    }
    text[at] = 0;
    return text;
}

// One read of the message's root (`kind` 0 read_string, 1 next_key, 2 read_text, 3 read_float64) with its room refused,
// then with room: whether the refusal was answered as a failed cursor, said, the value untouched, and the read whole.
static bool _cursor_read_refused(const char *text, uint32_t kind)
{
    refusing_allocator_t refusing = {.backing = g_allocator};
    allocator_t refused = refusing_allocator(&refusing);
    bool answered = false;
    bool whole = false;
    for (uint32_t pass = 0; pass < 2; pass++)
    {
        bool refuse = pass == 0;
        json::message_t message = {};
        if (!json::open_text(&refused, text, strlen(text), &message))
        {
            return false;
        }
        json::cursor_t cursor = json::root(&message);
        if (kind == 1 && !json::read_object(&cursor))
        {
            json::close(&message);
            return false;
        }
        static const char sentinel[] = "as it was";
        string_t value = {sentinel, 9};
        float64_t number = -1.0;
        refusing.refusing = refuse;
        bool read = kind == 0 ? json::read_string(&cursor, &value) : kind == 1 ? json::next_key(&cursor, &value)
                                                                 : kind == 2   ? json::read_text(&cursor, &refused, &value)
                                                                               : json::read_float64(&cursor, &number);
        refusing.refusing = false;
        if (refuse)
        {
            answered = !read && cursor.failed && message.failed && strstr(message.failure.message, "refused") != nullptr && value.data == sentinel && number == -1.0 && refusing.refused > 0;
        }
        else
        {
            whole = read && (kind == 3 ? number > 1.0e60 : (value.data != sentinel && value.length >= 4 && value.data[value.length] == 0));
            if (read && kind == 2)
            {
                free(&refused, (void *)value.data, (size_t)value.length + 1);
            }
        }
        json::close(&message);
    }
    return answered && whole && refusing.blocks == 0;
}

static void test_cursor_refusals()
{
    char *value = _long_escaped(false);
    char *key = _long_escaped(true);
    char number[80];
    memset(number, '9', 70); // past NUMBER_BUFFER (64): its text is copied into the message's arena
    number[70] = 0;
    bool read_string_answered = _cursor_read_refused(value, 0);
    bool next_key_answered = _cursor_read_refused(key, 1);
    bool read_text_answered = _cursor_read_refused("\"words\"", 2);
    bool read_float64_answered = _cursor_read_refused(number, 3);
    printf("a cursor's rooms refused: read_string %d, next_key %d, read_text %d, read_float64 %d\n", read_string_answered, next_key_answered, read_text_answered, read_float64_answered);
    CHECK(read_string_answered && next_key_answered && read_text_answered && read_float64_answered);
    free(g_allocator, value, _LONG_STRING_BYTES + 32);
    free(g_allocator, key, _LONG_STRING_BYTES + 32);
}

static void test_framer_lines()
{
    // A line is a message: '\n' ends it, a '\r' before it is not part of it, an empty line is none.
    json::framer_t framer = {};
    json::init(g_allocator, &framer);
    _taken_list_t list = {};
    const char *stream = "a\nb\r\n\n\r\n{\"x\": 1}\npartial";
    json::feed(&framer, stream, strlen(stream));
    _take_all(&framer, &list);
    CHECK(list.count == 3 && _taken_is(list, 0, "a") && _taken_is(list, 1, "b") && _taken_is(list, 2, "{\"x\": 1}"));
    json::end_input(&framer); // the last line had no newline: handed out once the input has ended
    _take_all(&framer, &list);
    CHECK(list.count == 4 && _taken_is(list, 3, "partial") && list.failed == 0);
    CHECK(!json::feed(&framer, "x\n", 2) && framer.failed && strstr(framer.failure, "fed after end_input"));
    json::destroy(&framer);

    // A whole message is taken from the piece it ends in, never held for the next.
    json::init(g_allocator, &framer);
    string_t message = {};
    json::feed(&framer, "{}\n", 3);
    CHECK(json::take(&framer, &message) == json::taken_t::message && _equals(message, "{}"));
    CHECK(json::take(&framer, &message) == json::taken_t::none);
    json::destroy(&framer);

    // Any pieces give the same messages: every size from one byte to the whole.
    const char *messages = "first\r\nsecond\n\n{\"third\": [1, 2]}\n\"fourth\"\r\n";
    size_t length = strlen(messages);
    uint32_t different = 0;
    for (size_t piece = 1; piece <= length; piece++)
    {
        json::init(g_allocator, &framer);
        _taken_list_t pieces = {};
        _feed_in_pieces(&framer, messages, length, piece, &pieces);
        if (!(pieces.count == 4 && _taken_is(pieces, 0, "first") && _taken_is(pieces, 1, "second") && _taken_is(pieces, 2, "{\"third\": [1, 2]}") && _taken_is(pieces, 3, "\"fourth\"")))
        {
            different++;
        }
        json::destroy(&framer);
    }
    CHECK(different == 0);

    // The bound: a line past it is passed over to its newline, never held, and reported once.
    json::framer_options_t bounded = {};
    bounded.maximum_message_bytes = 8;
    json::init(g_allocator, &framer, bounded);
    list = {};
    const char *bounded_lines = "0123456789\n{}\n01234567\n01234567\r\n";
    json::feed(&framer, bounded_lines, strlen(bounded_lines));
    _take_all(&framer, &list);
    CHECK(list.dropped == 1 && framer.dropped == 1 && list.count == 3 && _taken_is(list, 0, "{}") && _taken_is(list, 1, "01234567") && _taken_is(list, 2, "01234567"));
    list = {};
    json::feed(&framer, "0123456789abcdef", 16); // no end in sight: dropped now
    _take_all(&framer, &list);
    CHECK(list.dropped == 1 && framer.dropped == 2);
    json::feed(&framer, "ghijklmnopqrstuvwxyz", 20);
    CHECK(framer._bytes.length == 0); // its rest is passed over as it comes, not held
    json::feed(&framer, "xyz\n[1]\n", 8);
    _take_all(&framer, &list);
    CHECK(list.count == 1 && _taken_is(list, 0, "[1]") && list.dropped == 1);
    list = {};
    json::feed(&framer, "012345678", 9); // a byte past the bound, which a '\r' may yet make whole
    _take_all(&framer, &list);
    CHECK(list.dropped == 0 && list.count == 0);
    json::feed(&framer, "\n", 1);
    _take_all(&framer, &list);
    CHECK(list.dropped == 1 && list.count == 0);
    json::destroy(&framer);

    // Zero is valid: lines, and the default bound.
    json::framer_t zero = {};
    CHECK(json::feed(&zero, "[]\n", 3) && json::take(&zero, &message) == json::taken_t::message && _equals(message, "[]"));
    json::destroy(&zero);
}

static void test_framer_content_length()
{
    json::framer_options_t options = {};
    options.framing = json::framing_t::content_length;
    json::framer_t framer = {};

    // LSP's base protocol: any case of the name, white space about the value, Content-Type passed over.
    const char *stream = "Content-Length: 5\r\n\r\nhello"
                         "content-length:2\r\nContent-Type: application/vscode-jsonrpc; charset=utf-8\r\n\r\n[]"
                         "CONTENT-LENGTH:  11 \r\n\r\n{\"a\":[1,2]}";
    size_t length = strlen(stream);
    uint32_t different = 0;
    for (size_t piece = 1; piece <= length; piece++)
    {
        json::init(g_allocator, &framer, options);
        _taken_list_t pieces = {};
        _feed_in_pieces(&framer, stream, length, piece, &pieces);
        if (!(pieces.count == 3 && pieces.failed == 0 && _taken_is(pieces, 0, "hello") && _taken_is(pieces, 1, "[]") && _taken_is(pieces, 2, "{\"a\":[1,2]}")))
        {
            different++;
        }
        json::destroy(&framer);
    }
    CHECK(different == 0);

    // A piece that ends inside "Content-Length" waits for the rest.
    json::init(g_allocator, &framer, options);
    string_t message = {};
    json::feed(&framer, "Conte", 5);
    CHECK(json::take(&framer, &message) == json::taken_t::none);
    json::feed(&framer, "nt-Length: 5\r\n\r\nhel", 19);
    CHECK(json::take(&framer, &message) == json::taken_t::none);
    json::feed(&framer, "lo", 2);
    CHECK(json::take(&framer, &message) == json::taken_t::message && _equals(message, "hello"));
    CHECK(json::take(&framer, &message) == json::taken_t::none);
    json::end_input(&framer); // between messages: a clean end
    CHECK(json::take(&framer, &message) == json::taken_t::none && !framer.failed);
    json::destroy(&framer);

    // The bound: the body is passed over by its stated length, as it comes, and the stream goes on.
    json::framer_options_t bounded = options;
    bounded.maximum_message_bytes = 8;
    json::init(g_allocator, &framer, bounded);
    _taken_list_t list = {};
    json::feed(&framer, "Content-Length: 20\r\n\r\n0123456789", 32);
    _take_all(&framer, &list);
    CHECK(list.dropped == 1 && framer.dropped == 1 && list.count == 0);
    json::feed(&framer, "abcdefghij", 10);
    CHECK(framer._bytes.length == 0); // the rest of the body, never held
    json::feed(&framer, "Content-Length: 2\r\n\r\n[]", 23);
    _take_all(&framer, &list);
    CHECK(list.count == 1 && _taken_is(list, 0, "[]") && list.dropped == 1);
    json::destroy(&framer);

    // A header that cannot be read: the stream is over. No resync is guessed.
    struct _unreadable_t
    {
        const char *stream;
        const char *words;
    };
    static const _unreadable_t UNREADABLE[] = {
        {"Content-Length: abc\r\n\r\n", "is not a length"},
        {"Content-Length: 5x\r\n\r\nhello", "is not a length"},
        {"Content-Length:\r\n\r\n", "is not a length"},
        {"Content-Length: 99999999999999999999999\r\n\r\n", "is not a length"},
        {"X-Thing\r\n\r\n", "no ':'"},
        {"Content-Length: 2\r\nContent-Length: 2\r\n\r\n[]", "Content-Length twice"},
        {"Content-Lenght: 5\r\n\r\nhello", "no Content-Length"},
        {"\r\n", "no Content-Length"},
    };
    for (uint32_t row = 0; row < PYCO_COUNT_OF(UNREADABLE); row++)
    {
        json::init(g_allocator, &framer, options);
        json::feed(&framer, UNREADABLE[row].stream, strlen(UNREADABLE[row].stream));
        CHECK_ROW(UNREADABLE[row].stream, json::take(&framer, &message) == json::taken_t::failed && framer.failed && strstr(framer.failure, UNREADABLE[row].words));
        CHECK_ROW(UNREADABLE[row].stream, !json::feed(&framer, "Content-Length: 2\r\n\r\n[]", 23) && json::take(&framer, &message) == json::taken_t::failed);
        json::destroy(&framer);
    }
    // A header line past MAXIMUM_HEADER_BYTES, with no end in sight.
    json::init(g_allocator, &framer, options);
    char line[json::MAXIMUM_HEADER_BYTES + 8];
    memset(line, 'x', sizeof(line));
    json::feed(&framer, line, sizeof(line));
    CHECK(json::take(&framer, &message) == json::taken_t::failed && strstr(framer.failure, "longer than MAXIMUM_HEADER_BYTES"));
    json::destroy(&framer);
    // The input ended inside a message.
    json::init(g_allocator, &framer, options);
    json::feed(&framer, "Content-Length: 5\r\n\r\nhel", 24);
    CHECK(json::take(&framer, &message) == json::taken_t::none);
    json::end_input(&framer);
    CHECK(json::take(&framer, &message) == json::taken_t::failed && strstr(framer.failure, "ended inside a message"));
    json::destroy(&framer);
}

// Going out: what is written before and after a message, which is never copied; and the framer reads
// back what was framed.
static void test_framer_out()
{
    json::frame_t frame = {};
    CHECK(json::frame(json::framing_t::content_length, string("{\"a\":1}"), &frame));
    CHECK(string_equals(string_t{frame.before, frame.before_length}, string("Content-Length: 7\r\n\r\n")) && frame.after_length == 0);
    CHECK(json::frame(json::framing_t::lines, string("{\"a\":1}"), &frame));
    CHECK(frame.before_length == 0 && frame.after_length == 1 && frame.after[0] == '\n');
    CHECK(!json::frame(json::framing_t::lines, string("{\n}"), &frame)); // a line would end inside it
    CHECK(!json::frame(json::framing_t::lines, string(""), &frame));     // an empty line is no message

    for (uint32_t framing_index = 0; framing_index < 2; framing_index++)
    {
        json::framing_t framing = framing_index ? json::framing_t::content_length : json::framing_t::lines;
        list_t<char> stream = {};
        list_init(&stream, g_allocator);
        json::writer_t writer = {};
        json::init(g_allocator, &writer);
        for (int64_t number = 0; number < 5; number++)
        {
            json::reset(&writer);
            json::begin_object(&writer);
            json::write_key(&writer, string("n"));
            json::write_int64(&writer, number);
            json::write_key(&writer, string("text"));
            json::write_string(&writer, string("line\nbreak")); // escaped: never a raw newline
            json::end_object(&writer);
            string_t text = {};
            CHECK(json::finish(&writer, &text) && json::frame(framing, text, &frame));
            for (uint32_t index = 0; index < frame.before_length; index++)
            {
                list_push(&stream, frame.before[index]);
            }
            for (uint32_t index = 0; index < text.length; index++)
            {
                list_push(&stream, text.data[index]);
            }
            for (uint32_t index = 0; index < frame.after_length; index++)
            {
                list_push(&stream, frame.after[index]);
            }
        }
        json::destroy(&writer);
        json::framer_options_t options = {};
        options.framing = framing;
        json::framer_t framer = {};
        json::init(g_allocator, &framer, options);
        json::feed(&framer, stream.data, stream.length);
        string_t message = {};
        int64_t expected = 0;
        while (json::take(&framer, &message) == json::taken_t::message)
        {
            json::message_t opened = {};
            json::cursor_t cursor = {};
            int64_t number = -1;
            CHECK(json::open_text(g_allocator, message.data, message.length, &opened));
            cursor = json::root(&opened);
            CHECK(json::read_object(&cursor) && json::find(&cursor, string("n")) && json::read_int64(&cursor, &number) && number == expected);
            json::close(&opened);
            expected++;
        }
        CHECK(expected == 5 && !framer.failed);
        json::destroy(&framer);
        list_free(&stream);
    }
}

// ---- the fast scan: every stop at every offset ------------------------------------------------

// The scans test eight bytes at a time from wherever a string starts, and walk the word that stopped
// them a byte at a time - the open pass's, the read side's (_passed_run, which stops only at a quote or
// a backslash and checks bytes past ASCII again only in a message with a replacement) and the writer's
// _plain_run; a stop one misses at one offset of the eight is a string read wrong.
// So each class of stop is put at every offset of three words, in a value, in a key, and through
// the writer.
struct _stop_t
{
    const char *name;
    const char *bytes;    // what is put at the offset
    bool opens;           // the message opens
    const char *decoded;  // and the string reads as these bytes there (null: as `bytes`)
    bool view;            // and is a view into the message
    bool replaced;        // and the message says it held something that is not Unicode
    const char *written;  // the writer writes it as this
    bool writer_replaced; // and says it replaced something
};

static const _stop_t STOPS[] = {
    {"an escape", "\\n", true, "\n", false, false, "\\\\n", false},
    {"a quote, escaped", "\\\"", true, "\"", false, false, "\\\\\\\"", false},
    {"a raw control character", "\x1f", false, nullptr, false, false, "\\u001f", false},
    {"DEL", "\x7f", true, nullptr, true, false, "\x7f", false},
    {"a lone continuation byte", "\x80", true, "\xef\xbf\xbd", false, true, "\xef\xbf\xbd", true},
    {"a byte no UTF-8 has", "\xff", true, "\xef\xbf\xbd", false, true, "\xef\xbf\xbd", true},
    {"two bytes of UTF-8", "\xc3\xa9", true, nullptr, true, false, "\xc3\xa9", false},
    {"three bytes of UTF-8", "\xe3\x81\x82", true, nullptr, true, false, "\xe3\x81\x82", false},
    {"four bytes of UTF-8", "\xf0\x9f\x98\x80", true, nullptr, true, false, "\xf0\x9f\x98\x80", false},
    {"a real U+FFFD", "\xef\xbf\xbd", true, nullptr, true, false, "\xef\xbf\xbd", false},
    {"a sequence cut short", "\xe3\x81", true, "\xef\xbf\xbd\xef\xbf\xbd", false, true, "\xef\xbf\xbd\xef\xbf\xbd", true},
};

static void test_scan_offsets()
{
    for (uint32_t stop_index = 0; stop_index < PYCO_COUNT_OF(STOPS); stop_index++)
    {
        const _stop_t &stop = STOPS[stop_index];
        size_t stop_length = strlen(stop.bytes);
        const char *decoded = stop.decoded ? stop.decoded : stop.bytes;
        uint32_t wrong = 0;
        for (uint32_t at = 0; at < 24; at++)
        {
            // The string's body: 40 bytes of 'a' with the stop at `at`.
            char body[64];
            memset(body, 'a', at);
            memcpy(body + at, stop.bytes, stop_length);
            uint32_t body_length = 40;
            memset(body + at + stop_length, 'a', body_length - at - stop_length);
            char wanted[64];
            memset(wanted, 'a', at);
            size_t decoded_length = strlen(decoded);
            memcpy(wanted + at, decoded, decoded_length);
            memset(wanted + at + decoded_length, 'a', body_length - at - stop_length);
            string_t expected = {wanted, (uint32_t)(body_length - stop_length + decoded_length)};
            for (uint32_t in_key = 0; in_key < 2; in_key++)
            {
                char text[128];
                int length = in_key ? snprintf(text, sizeof(text), "{\"%.*s\":1}", (int)body_length, body) : snprintf(text, sizeof(text), "[\"%.*s\"]", (int)body_length, body);
                json::message_t message = {};
                bool opened = json::open_text(g_allocator, text, (size_t)length, &message);
                string_t value = {};
                bool right = opened == stop.opens;
                if (opened)
                {
                    right = right && _first_string(message, &value) && string_equals(value, expected) && _inside(message, value) == stop.view && message.replaced == stop.replaced;
                }
                else
                {
                    right = right && message.failure.offset == 2 + at; // the byte itself, after `["` or `{"`
                }
                if (!right)
                {
                    wrong++;
                    printf("      %s at %u in a %s: opened %d (%s)\n", stop.name, at, in_key ? "key" : "value", opened, message.failure.message);
                }
                json::close(&message);
            }
            // The writer, with the same stop at the same offset; what it writes reads back.
            json::writer_t writer = {};
            json::init(g_allocator, &writer);
            json::write_string(&writer, string_t{body, body_length});
            static const char FILLER[] = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
            char written[128];
            int written_length = snprintf(written, sizeof(written), "\"%.*s%s%.*s\"", (int)at, FILLER, stop.written, (int)(body_length - at - stop_length), FILLER);
            string_t text = {};
            if (!json::finish(&writer, &text) || !string_equals(text, string_t{written, (uint32_t)written_length}) || writer.replaced != stop.writer_replaced)
            {
                wrong++;
                printf("      the writer, %s at %u: wrote %.*s\n", stop.name, at, (int)text.length, text.data);
            }
            json::destroy(&writer);
        }
        CHECK_ROW(stop.name, wrong == 0);
    }
}

// ---- strings read as a passed message's: text past ASCII and escapes, many of them ------------

// Strings like a social feed's - runs of multibyte text, emoji, escapes and ASCII - read back through
// every read-side path: read_string (a view when nothing needs decoding, else decoded), next_key, and
// find by the decoded key. Half the messages hold a byte that is not UTF-8 somewhere, so `replaced` is
// set and every string in them is looked at again by the read side; the other half are all UTF-8 and
// the read side never looks past a quote or a backslash. What each string reads as is built beside it.
struct _piece_t
{
    const char *text;    // as written in the message
    const char *decoded; // as a read gives it
    bool escape;         // a read must decode it
};

static const _piece_t FEED_PIECES[] = {
    {"plain ascii text ", "plain ascii text ", false},
    {"\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xe3\x81\xae\xe3\x83\x86\xe3\x82\xad\xe3\x82\xb9\xe3\x83\x88", "\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e\xe3\x81\xae\xe3\x83\x86\xe3\x82\xad\xe3\x82\xb9\xe3\x83\x88", false},
    {"caf\xc3\xa9 ", "caf\xc3\xa9 ", false},
    {"\xf0\x9f\x98\x80\xf0\x9f\x8e\x89", "\xf0\x9f\x98\x80\xf0\x9f\x8e\x89", false},
    {"\xef\xbf\xbd", "\xef\xbf\xbd", false},
    {"\\n", "\n", true},
    {"\\u3042", "\xe3\x81\x82", true},
    {"\\ud83d\\ude00", "\xf0\x9f\x98\x80", true},
    {"\\\"quoted\\\"", "\"quoted\"", true},
    {"\\/", "/", true},
};
// Not UTF-8: a lead and one continuation, then a byte no piece starts with a continuation byte - so
// two bytes that each read as U+FFFD, and a string a read must decode.
static const _piece_t FEED_BROKEN_PIECE = {"\xe3\x81", "\xef\xbf\xbd\xef\xbf\xbd", true};

static void test_read_strings_past_ascii()
{
    uint32_t wrong = 0;
    uint64_t pattern = 0x3c6ef372fe94f82bull;
    for (uint32_t document = 0; document < 400; document++)
    {
        constexpr uint32_t MEMBERS = 12;
        char text[16384];
        char expected_keys[MEMBERS][1024];
        char expected_values[MEMBERS][1024];
        bool value_decoded[MEMBERS] = {};
        uint32_t length = 0;
        bool broken = document % 2 == 1;
        bool replacing = false; // a broken piece was put in
        text[length++] = '{';
        for (uint32_t member = 0; member < MEMBERS; member++)
        {
            for (uint32_t part = 0; part < 2; part++) // the key, then the value
            {
                char *expected = part == 0 ? expected_keys[member] : expected_values[member];
                uint32_t expected_length = 0;
                bool decoded = false;
                if (part == 0)
                {
                    expected_length = (uint32_t)snprintf(expected, 1024, "k%u ", member); // keys stay distinct
                    length += (uint32_t)snprintf(text + length, sizeof(text) - length, "%s\"k%u ", member ? "," : "", member);
                }
                else
                {
                    text[length++] = ':';
                    text[length++] = '"';
                }
                pattern = pattern * 6364136223846793005ull + 1442695040888963407ull;
                uint32_t pieces = 1 + (uint32_t)((pattern >> 40) % 12);
                for (uint32_t index = 0; index < pieces; index++)
                {
                    pattern = pattern * 6364136223846793005ull + 1442695040888963407ull;
                    bool breaks = broken && (pattern >> 33) % 23 == 0;
                    replacing = replacing || breaks;
                    const _piece_t &piece = breaks ? FEED_BROKEN_PIECE : FEED_PIECES[(pattern >> 40) % PYCO_COUNT_OF(FEED_PIECES)];
                    uint32_t piece_length = (uint32_t)strlen(piece.text);
                    memcpy(text + length, piece.text, piece_length);
                    length += piece_length;
                    uint32_t decoded_length = (uint32_t)strlen(piece.decoded);
                    memcpy(expected + expected_length, piece.decoded, decoded_length);
                    expected_length += decoded_length;
                    decoded = decoded || piece.escape;
                }
                expected[expected_length] = 0;
                text[length++] = '"';
                if (part == 1)
                {
                    value_decoded[member] = decoded;
                }
            }
        }
        text[length++] = '}';
        json::message_t message = {};
        if (!json::open_text(g_allocator, text, length, &message))
        {
            wrong++;
            printf("      document %u did not open: %s\n", document, message.failure.message);
            json::close(&message);
            continue;
        }
        bool right = message.replaced == replacing;
        json::cursor_t object = json::root(&message);
        right = right && json::read_object(&object);
        string_t key = {};
        for (uint32_t member = 0; right && member < MEMBERS; member++)
        {
            string_t value = {};
            right = json::next_key(&object, &key) && _equals(key, expected_keys[member]) && json::read_string(&object, &value) && _equals(value, expected_values[member]) &&
                    _inside(message, value) == !value_decoded[member];
            json::cursor_t found = json::root(&message);
            string_t again = {};
            right = right && json::read_object(&found) && json::find(&found, string(expected_keys[member])) && json::read_string(&found, &again) && _equals(again, expected_values[member]);
        }
        if (!right)
        {
            wrong++;
            printf("      document %u (%s) read wrong\n", document, broken ? "with a replacement" : "all UTF-8");
        }
        json::close(&message);
    }
    CHECK(wrong == 0);
}

// ---- the sweep: JSONTestSuite's test_parsing/, a clone given on the command line ---------------

// Whether an integer's digits fit in 64 bits: an int64's when negative, a uint64's when not. Asked of
// the text, so the walk below never tries a read that fails - a failed read is the message's first
// failure, and the fuzz reads that to know why a walk stopped.
static bool _integer_fits(string_t token)
{
    bool negative = token.data[0] == '-';
    string_t digits = negative ? string_t{token.data + 1, token.length - 1} : token;
    const char *limit = negative ? "9223372036854775808" : "18446744073709551615";
    uint32_t limit_length = (uint32_t)strlen(limit);
    return digits.length < limit_length || (digits.length == limit_length && memcmp(digits.data, limit, limit_length) <= 0);
}

// The value ahead written through `writer`, every value read: an integer that fits as an int64 or a
// uint64, any other number as a float64. False when a read fails - in a message that opened, only a
// number past a finite float64 can, and that read's words are the message's first failure.
static bool _canonical(json::cursor_t *cursor, json::writer_t *writer)
{
    switch (json::peek(cursor))
    {
    case json::kind_t::object:
    {
        json::read_object(cursor);
        json::begin_object(writer);
        string_t key = {};
        while (json::next_key(cursor, &key))
        {
            json::write_key(writer, key);
            if (!_canonical(cursor, writer))
            {
                return false;
            }
        }
        json::end_object(writer);
        return !cursor->failed;
    }
    case json::kind_t::array:
    {
        json::read_array(cursor);
        json::begin_array(writer);
        while (json::next_element(cursor))
        {
            if (!_canonical(cursor, writer))
            {
                return false;
            }
        }
        json::end_array(writer);
        return !cursor->failed;
    }
    case json::kind_t::string:
    {
        string_t value = {};
        if (!json::read_string(cursor, &value))
        {
            return false;
        }
        json::write_string(writer, value);
        return true;
    }
    case json::kind_t::number:
    {
        json::cursor_t at_token = *cursor;
        string_t token = {};
        json::read_raw(&at_token, &token);
        bool integer = !memchr(token.data, '.', token.length) && !memchr(token.data, 'e', token.length) && !memchr(token.data, 'E', token.length);
        bool negative_zero = string_equals(token, string("-0")); // -0.0's own spelling: read as an integer it would come back 0
        if (integer && !negative_zero && _integer_fits(token))
        {
            if (token.data[0] == '-')
            {
                int64_t signed_value = 0;
                json::read_int64(cursor, &signed_value);
                json::write_int64(writer, signed_value);
            }
            else
            {
                uint64_t unsigned_value = 0;
                json::read_uint64(cursor, &unsigned_value);
                json::write_uint64(writer, unsigned_value);
            }
            return !cursor->failed;
        }
        float64_t real = 0.0;
        if (!json::read_float64(cursor, &real))
        {
            return false;
        }
        json::write_float64(writer, real);
        return true;
    }
    case json::kind_t::boolean:
    {
        bool value = false;
        json::read_bool(cursor, &value);
        json::write_bool(writer, value);
        return true;
    }
    case json::kind_t::null:
        json::read_null(cursor);
        json::write_null(writer);
        return true;
    case json::kind_t::none:
        return false;
    }
    return false;
}

// `text` opened, walked and written: its canonical text, in `writer`. When it opens but the walk
// stops, `out_of_range` (if asked) says whether that was a number past a finite float64.
static bool _canonical_text(const char *text, size_t length, json::writer_t *writer, string_t *canonical, bool *out_of_range = nullptr)
{
    json::message_t message = {};
    bool opened = json::open_text(g_allocator, text, length, &message);
    json::cursor_t cursor = json::root(&message);
    json::reset(writer);
    bool walked = opened && _canonical(&cursor, writer) && json::finish(writer, canonical);
    if (out_of_range)
    {
        *out_of_range = opened && !walked && strstr(message.failure.message, "which is out of its range") != nullptr;
    }
    json::close(&message);
    return walked;
}

// A refusal's place: inside the text, and its line and column what counting from the start gives.
static bool _refusal_placed(const json::message_t &message, const char *text, size_t length)
{
    if (!message.failed || message.failure.offset > length || message.failure.message[0] == 0)
    {
        return false;
    }
    uint32_t line = 1;
    uint64_t line_start = 0;
    for (uint64_t offset = 0; offset < message.failure.offset; offset++)
    {
        if (text[offset] == '\n')
        {
            line++;
            line_start = offset + 1;
        }
    }
    return message.failure.line == line && message.failure.column == message.failure.offset - line_start + 1;
}

struct _sweep_t
{
    uint32_t accepted; // y_
    uint32_t refused;  // n_
    uint32_t defined;  // i_
    uint32_t failures;
};

static void _sweep_file(const char *directory, const char *name, const char *text, size_t length, _sweep_t *sweep)
{
    bool right = false;
    if (strncmp(name, "y_", 2) == 0)
    {
        // Accepted, walked, written, and the written text reopened to the same text: a fixpoint.
        sweep->accepted++;
        json::writer_t first = {};
        json::writer_t second = {};
        json::init(g_allocator, &first);
        json::init(g_allocator, &second);
        string_t once = {};
        string_t twice = {};
        right = _canonical_text(text, length, &first, &once) && _canonical_text(once.data, once.length, &second, &twice) && string_equals(once, twice);
        json::destroy(&first);
        json::destroy(&second);
    }
    else if (strncmp(name, "n_", 2) == 0)
    {
        sweep->refused++;
        json::message_t message = {};
        right = !json::open_text(g_allocator, text, length, &message) && _refusal_placed(message, text, length);
        json::close(&message);
    }
    else if (strncmp(name, "i_", 2) == 0)
    {
        // The file is the tree's row: its bytes the row's, its outcome the row's.
        sweep->defined++;
        size_t name_length = strlen(name) - 5; // ".json"
        const _defined_t *row = nullptr;
        for (uint32_t row_index = 0; row_index < PYCO_COUNT_OF(DEFINED); row_index++)
        {
            if (strlen(DEFINED[row_index].name) == name_length && strncmp(DEFINED[row_index].name, name, name_length) == 0)
            {
                row = &DEFINED[row_index];
            }
        }
        if (row)
        {
            list_t<char> made = {};
            size_t row_length = 0;
            const char *row_text = _defined_bytes(*row, &row_length, &made);
            right = row_length == length && memcmp(row_text, text, length) == 0;
            list_free(&made);
            uint64_t failures_before = g_failures;
            _check_defined(*row);
            right = right && g_failures == failures_before;
            if (row->kind == _defined_kind_t::marked)
            {
                // ... and the file opener skips the mark a message may not have.
                char *path = string_format(g_allocator, "%s/%s", directory, name);
                json::message_t message = {};
                json::cursor_t cursor = {};
                right = right && json::open(g_allocator, path, &message);
                cursor = json::root(&message);
                right = right && json::read_object(&cursor) && !json::next_key(&cursor, nullptr) && !cursor.failed;
                json::close(&message);
                free(g_allocator, path, strlen(path) + 1);
            }
        }
    }
    if (!right)
    {
        sweep->failures++;
        printf("      sweep: %s\n", name);
    }
}

static void test_sweep(const char *directory)
{
    list_t<filesystem::entry_t> entries = {};
    list_init(&entries, g_allocator);
    bool listed = filesystem::glob(g_allocator, directory, "*.json", &entries);
    CHECK(listed);
    _sweep_t sweep = {};
    for (uint32_t entry_index = 0; entry_index < entries.length; entry_index++)
    {
        const char *name = entries.data[entry_index].name.data;
        char *path = string_format(g_allocator, "%s/%s", directory, name);
        void *data = nullptr;
        size_t size = 0;
        if (!filesystem::read(g_allocator, path, &data, &size))
        {
            sweep.failures++;
            printf("      sweep: %s could not be read\n", name);
        }
        else if (strncmp(name, "y_", 2) != 0 && strncmp(name, "n_", 2) != 0 && strncmp(name, "i_", 2) != 0)
        {
            sweep.failures++;
            printf("      sweep: %s is none of y_, n_ and i_\n", name);
        }
        else
        {
            _sweep_file(directory, name, (const char *)data, size, &sweep);
        }
        if (data)
        {
            free(g_allocator, data, size + 1);
        }
        free(g_allocator, path, strlen(path) + 1);
    }
    filesystem::free_entries(g_allocator, &entries);
    printf("sweep %s: %u y_ accepted and written to a fixpoint, %u n_ refused in place, %u i_ the tree's, %u failure(s)\n", directory, sweep.accepted, sweep.refused, sweep.defined, sweep.failures);
    CHECK(sweep.failures == 0 && sweep.accepted > 0 && sweep.refused > 0 && sweep.defined == PYCO_COUNT_OF(DEFINED));
}

// ---- the container index: a container passed in one step -------------------------------------

static void test_index()
{
    // find past containers before the key and after it, then into one of them.
    json::message_t message = {};
    CHECK(_open("{\"a\": {\"x\": [1, {\"y\": 2}], \"z\": {}}, \"b\": [[], [3, [4]]], \"c\": 5, \"d\": [{}, {\"e\": 6}]}", &message));
    json::cursor_t object = json::root(&message);
    CHECK(json::read_object(&object));
    json::cursor_t at = object;
    int32_t number = 0;
    CHECK(json::find(&at, string("c")) && json::read_int32(&at, &number) && number == 5);
    at = object;
    CHECK(json::find(&at, string("d")) && json::read_array(&at) && json::next_element(&at) && json::skip(&at) && json::next_element(&at) && json::read_object(&at) && json::find(&at, string("e")) && json::read_int32(&at, &number) && number == 6);
    at = object;
    CHECK(json::find(&at, string("b")) && json::read_array(&at) && json::next_element(&at) && json::next_element(&at) && json::read_array(&at) && json::next_element(&at) && json::read_int32(&at, &number) && number == 3);
    CHECK(json::next_element(&at) && json::read_array(&at) && json::next_element(&at) && json::read_int32(&at, &number) && number == 4);
    at = object;
    CHECK(json::find(&at, string("a")) && json::read_object(&at) && json::find(&at, string("x")) && json::read_array(&at) && json::next_element(&at) && json::next_element(&at) && json::read_object(&at));
    CHECK(json::find(&at, string("y")) && json::read_int32(&at, &number) && number == 2);
    // ... and a checkpoint taken before a pass reads on from where it was, its own ordinal kept.
    json::cursor_t before = object;
    json::cursor_t passed = object;
    string_t key = {};
    CHECK(json::next_key(&passed, &key) && json::skip(&passed) && json::next_key(&passed, &key) && _equals(key, "b"));
    CHECK(json::next_key(&before, &key) && _equals(key, "a") && json::read_object(&before) && json::next_key(&before, &key) && _equals(key, "x"));
    // read_raw of a container: its exact bytes, and the cursor on past every container inside it.
    string_t raw = {};
    CHECK(json::read_raw(&before, &raw) && _equals(raw, "[1, {\"y\": 2}]") && json::next_key(&before, &key) && _equals(key, "z") && json::read_object(&before));
    CHECK(!json::next_key(&before, &key) && !json::next_key(&before, &key) && json::next_key(&before, &key) && _equals(key, "b"));
    // leave from two levels down, then the next member of the root.
    json::cursor_t deep = object;
    CHECK(json::find(&deep, string("a")) && json::read_object(&deep) && json::next_key(&deep, &key) && json::read_array(&deep) && json::next_element(&deep));
    CHECK(json::leave(&deep) && json::leave(&deep) && deep.depth == 1 && json::next_key(&deep, &key) && _equals(key, "b") && json::read_array(&deep) && json::next_element(&deep) && json::read_array(&deep));
    CHECK(!json::next_element(&deep) && json::next_element(&deep) && json::read_array(&deep) && json::next_element(&deep) && json::read_int32(&deep, &number) && number == 3);
    json::close(&message);

    // Past the bit stacks' first word: 100 levels, each an array whose first element is a container
    // to pass, and whose second leads on down.
    list_t<char> text = {};
    list_init(&text, g_allocator);
    for (uint32_t level = 0; level < 100; level++)
    {
        _append(&text, "[{\"skip\": [[1], {}]}, ", 22);
    }
    _append(&text, "7", 1);
    for (uint32_t level = 0; level < 100; level++)
    {
        _append(&text, "]", 1);
    }
    CHECK(json::open_text(g_allocator, text.data, text.length, &message) && message._containers.length == 100 * 5); // the level's array, the object, its array and the two inside
    json::cursor_t cursor = json::root(&message);
    bool walked = true;
    for (uint32_t level = 0; level < 100 && walked; level++)
    {
        walked = json::read_array(&cursor) && json::next_element(&cursor) && json::skip(&cursor) && json::next_element(&cursor);
    }
    CHECK(walked && json::read_int32(&cursor, &number) && number == 7);
    for (uint32_t level = 0; level < 100 && walked; level++)
    {
        walked = !json::next_element(&cursor) && !cursor.failed;
    }
    CHECK(walked && cursor.depth == 0 && cursor.offset == message.length);
    json::close(&message);
    list_free(&text);
}

// Each object's every key that is there once, found from where the object begins, lands on the
// value a member-by-member walk finds for it - the index's every jump, checked against the bytes.
static bool _finds_agree(json::cursor_t *cursor, uint32_t depth)
{
    switch (json::peek(cursor))
    {
    case json::kind_t::object:
    {
        json::cursor_t object = *cursor;
        json::read_object(&object);
        json::cursor_t walk = object;
        string_t keys[64];
        string_t values[64];
        uint32_t count = 0;
        string_t key = {};
        while (json::next_key(&walk, &key))
        {
            json::cursor_t value = walk;
            if (count < 64)
            {
                keys[count] = key;
                json::read_raw(&value, &values[count]);
                count++;
            }
            bool passed = depth < 64 ? _finds_agree(&walk, depth + 1) : json::skip(&walk); // the value, passed either way
            if (!passed)
            {
                return false;
            }
        }
        for (uint32_t index = 0; index < count; index++)
        {
            uint32_t copies = 0;
            for (uint32_t other = 0; other < count; other++)
            {
                copies += string_equals(keys[other], keys[index]);
            }
            json::cursor_t found = object;
            string_t raw = {};
            if (copies == 1 && !(json::find(&found, keys[index]) && json::read_raw(&found, &raw) && string_equals(raw, values[index])))
            {
                return false;
            }
        }
        *cursor = walk;
        return !walk.failed;
    }
    case json::kind_t::array:
    {
        json::read_array(cursor);
        while (json::next_element(cursor))
        {
            bool passed = depth < 64 ? _finds_agree(cursor, depth + 1) : json::skip(cursor);
            if (!passed)
            {
                return false;
            }
        }
        return !cursor->failed;
    }
    default:
        return json::skip(cursor);
    }
}

static bool _finds_agree_in(const char *text, size_t length)
{
    json::message_t message = {};
    bool agree = true;
    if (json::open_text(g_allocator, text, length, &message))
    {
        json::cursor_t cursor = json::root(&message);
        agree = _finds_agree(&cursor, 0);
    }
    json::close(&message);
    return agree;
}

// ---- the fuzz: generated, mutated, chunked ----------------------------------------------------

// Seeded, so one line reproduces a failure: pyco-json-tests --seed N --fuzz <its document + 1>. The
// standing run - seed 14, the documents below - is part of every run of the suite; the long ones run
// by hand through tests/json/long_fuzz.cmake.
static uint64_t g_fuzz_seed = 14;        // --seed N
static uint32_t g_fuzz_documents = 1200; // --fuzz N

static const _shape_t FUZZ_SHAPE = {100, 150, 40};

static const char *const DICTIONARY[] = {"{", "}", "[", "]", ",", ":", "\"", "\\", "\\u", "\\ud800", "\\uDC00", "true", "nul", "1e+", "1.", "0x", "-", "\xff", "\xed\xa0\x80", " ", "\n", "\r"};

// One to three edits of `text` into `out` (room for length + 64). -> the mutant's length.
static size_t _mutate(_random_t *random, const char *text, size_t length, char *out)
{
    memcpy(out, text, length);
    size_t size = length;
    uint32_t edits = 1 + _below(random, 3);
    for (uint32_t edit = 0; edit < edits; edit++)
    {
        uint32_t where = size ? _below(random, (uint32_t)size) : 0;
        switch (_below(random, 8))
        {
        case 0: // a byte changed
            if (size)
            {
                out[where] = (char)(_random(random) >> 40);
            }
            break;
        case 1: // a byte inserted
            memmove(out + where + 1, out + where, size - where);
            out[where] = (char)(_random(random) >> 40);
            size++;
            break;
        case 2: // a byte deleted
            if (size)
            {
                memmove(out + where, out + where + 1, size - where - 1);
                size--;
            }
            break;
        case 3: // a span deleted
            if (size)
            {
                size_t span = 1 + _below(random, (uint32_t)minimum<size_t>(16, size - where));
                memmove(out + where, out + where + span, size - where - span);
                size -= span;
            }
            break;
        case 4: // a span duplicated somewhere
            if (size)
            {
                size_t span = 1 + _below(random, (uint32_t)minimum<size_t>(16, size - where));
                char copy[16];
                memcpy(copy, out + where, span);
                size_t to = _below(random, (uint32_t)size + 1);
                memmove(out + to + span, out + to, size - to);
                memcpy(out + to, copy, span);
                size += span;
            }
            break;
        case 5: // two bytes swapped
            if (size > 1)
            {
                size_t other = _below(random, (uint32_t)size);
                char byte = out[where];
                out[where] = out[other];
                out[other] = byte;
            }
            break;
        case 6: // cut short
            size = _below(random, (uint32_t)size + 1);
            break;
        default: // a token inserted
        {
            const char *token = DICTIONARY[_below(random, PYCO_COUNT_OF(DICTIONARY))];
            size_t token_length = strlen(token);
            memmove(out + where + token_length, out + where, size - where);
            memcpy(out + where, token, token_length);
            size += token_length;
            break;
        }
        }
    }
    return size;
}

static void _fuzz_failure(uint32_t document, const char *what, const char *bytes, size_t length)
{
    g_failures++;
    printf("FAIL fuzz: --seed %llu, document %u: %s", (unsigned long long)g_fuzz_seed, document, what);
    if (bytes)
    {
        printf(" - the text (%zu bytes): ", length);
        for (size_t index = 0; index < length && index < 96; index++)
        {
            uint8_t byte = (uint8_t)bytes[index];
            if (byte >= 0x20 && byte < 0x7f && byte != '\\')
            {
                printf("%c", byte);
            }
            else
            {
                printf("\\x%02x", byte);
            }
        }
        if (length > 96)
        {
            printf("...");
        }
    }
    printf("\n");
}

// A mutant, in a heap block of exactly its size - a read past it is a read ASan sees, so the block is
// the default allocator's, malloc's own size: the tracking allocator's canaries after a block would
// take that read for theirs - either refused in place, or walked and written to a fixpoint; a walk
// may stop only on a number past a finite float64.
static void _fuzz_mutant(uint32_t document, const char *mutant, size_t length, json::writer_t *first, json::writer_t *second)
{
    g_checks++;
    char *exact = (char *)allocate(allocator_default(), length ? length : 1, 1);
    memcpy(exact, mutant, length);
    json::message_t message = {};
    if (!json::open_text(g_allocator, exact, length, &message))
    {
        if (!_refusal_placed(message, exact, length))
        {
            _fuzz_failure(document, "a mutant refused out of place", exact, length);
        }
    }
    else
    {
        string_t once = {};
        string_t twice = {};
        bool out_of_range = false;
        if (_canonical_text(exact, length, first, &once, &out_of_range))
        {
            if (!_canonical_text(once.data, once.length, second, &twice) || !string_equals(once, twice))
            {
                _fuzz_failure(document, "a mutant opened but written to no fixpoint", exact, length);
            }
        }
        else if (!out_of_range)
        {
            _fuzz_failure(document, "a mutant opened but its walk stopped on something other than a number's range", exact, length);
        }
        if (!_finds_agree_in(exact, length))
        {
            _fuzz_failure(document, "in a mutant, a find landed elsewhere than a walk", exact, length);
        }
    }
    json::close(&message);
    free(allocator_default(), exact, length ? length : 1);
}

// The document and two small messages framed, fed in random pieces - and byte by byte - and the same
// three taken out.
static void _fuzz_chunks(uint32_t document, _random_t *random, string_t text)
{
    static const char *const OTHERS[] = {"[1]", "{\"a\":\"b\"}"};
    for (uint32_t framing_index = 0; framing_index < 2; framing_index++)
    {
        json::framing_t framing = framing_index ? json::framing_t::content_length : json::framing_t::lines;
        string_t messages[3] = {text, string(OTHERS[0]), string(OTHERS[1])};
        list_t<char> stream = {};
        list_init(&stream, g_allocator);
        bool framed = true;
        for (uint32_t message_index = 0; message_index < 3; message_index++)
        {
            json::frame_t frame = {};
            framed = framed && json::frame(framing, messages[message_index], &frame);
            _append(&stream, frame.before, frame.before_length);
            _append(&stream, messages[message_index].data, messages[message_index].length);
            _append(&stream, frame.after, frame.after_length);
        }
        if (!framed)
        {
            list_free(&stream);
            continue; // an indented document is no line
        }
        for (uint32_t pass = 0; pass < 2; pass++)
        {
            g_checks++;
            json::framer_options_t options = {};
            options.framing = framing;
            json::framer_t framer = {};
            json::init(g_allocator, &framer, options);
            uint32_t taken = 0;
            bool right = true;
            for (uint32_t offset = 0; offset < stream.length;)
            {
                uint32_t piece = pass ? 1 : 1 + _below(random, 97);
                piece = minimum(piece, stream.length - offset);
                json::feed(&framer, stream.data + offset, piece);
                offset += piece;
                string_t message = {};
                json::taken_t result;
                while ((result = json::take(&framer, &message)) == json::taken_t::message)
                {
                    right = right && taken < 3 && string_equals(message, messages[taken]);
                    taken++;
                }
                right = right && result == json::taken_t::none;
            }
            if (!right || taken != 3)
            {
                _fuzz_failure(document, pass ? "framed messages fed byte by byte came out otherwise" : "framed messages fed in pieces came out otherwise", stream.data, stream.length);
            }
            json::destroy(&framer);
        }
        list_free(&stream);
    }
}

static void test_fuzz()
{
    json::writer_t first = {};
    json::writer_t second = {};
    json::init(g_allocator, &first);
    json::init(g_allocator, &second);
    list_t<char> mutant = {};
    list_init(&mutant, g_allocator);
    for (uint32_t document = 0; document < g_fuzz_documents; document++)
    {
        // Written, then read back as written.
        uint64_t seed = g_fuzz_seed * 0x9e3779b97f4a7c15ull + document;
        json::writer_options_t options = {};
        _random_t random = {seed};
        options.indent = _below(&random, 4) == 0 ? 2 : 0;
        json::writer_t writer = {};
        json::init(g_allocator, &writer, options);
        _random_t replayed = random;
        _replay(&random, FUZZ_SHAPE, &writer, nullptr, 0);
        string_t text = {};
        json::message_t message = {};
        g_checks++;
        bool finished = json::finish(&writer, &text);
        bool opened = finished && json::open_text(g_allocator, text.data, text.length, &message);
        json::cursor_t cursor = json::root(&message);
        if (!opened || !_replay(&replayed, FUZZ_SHAPE, nullptr, &cursor, 0))
        {
            _fuzz_failure(document, "written, but not read back as written", finished ? text.data : nullptr, finished ? text.length : 0);
        }
        json::close(&message);
        if (finished && !_finds_agree_in(text.data, text.length))
        {
            _fuzz_failure(document, "a find landed elsewhere than a walk", text.data, text.length);
        }
        // Eight mutants of it.
        for (uint32_t mutant_index = 0; finished && mutant_index < 8; mutant_index++)
        {
            if (!list_reserve(&mutant, text.length + 64))
            {
                CHECK(false); // the mutant's room, the suite's allocator's
                break;
            }
            size_t length = _mutate(&random, text.data, text.length, mutant.data);
            _fuzz_mutant(document, mutant.data, length, &first, &second);
        }
        // Every sixteenth, framed and fed in pieces.
        if (finished && document % 16 == 0)
        {
            _fuzz_chunks(document, &random, text);
        }
        json::destroy(&writer);
    }
    list_free(&mutant);
    json::destroy(&first);
    json::destroy(&second);
}

int main(int argument_count, char **arguments)
{
    // --seed N and --fuzz N size the fuzz, --time-limit S keeps a long run's limit (tests/watchdog.h),
    // and anything else is JSONTestSuite's test_parsing directory to sweep.
    test_watchdog_t watchdog = {};
    const char *sweep_directory = nullptr;
    for (int32_t argument_index = 1; argument_index < argument_count; argument_index++)
    {
        const char *argument = arguments[argument_index];
        bool has_value = argument_index + 1 < argument_count;
        if (strcmp(argument, "--seed") == 0 && has_value)
        {
            g_fuzz_seed = (uint64_t)strtoull(arguments[++argument_index], nullptr, 10);
        }
        else if (strcmp(argument, "--fuzz") == 0 && has_value)
        {
            g_fuzz_documents = (uint32_t)strtoul(arguments[++argument_index], nullptr, 10);
        }
        else if (strcmp(argument, "--time-limit") == 0 && has_value)
        {
            if (!test_watchdog_start(&watchdog, "pyco-json-tests", arguments[++argument_index]))
            {
                return 2;
            }
        }
        else if (argument[0] == '-')
        {
            printf("pyco-json-tests: no flag \"%s\" - --seed N, --fuzz N, --time-limit S, or a test_parsing directory\n", argument);
            return 2;
        }
        else
        {
            sweep_directory = argument;
        }
    }
    tracking_allocator_t tracking = {};
    tracking_init(&tracking, {});
    allocator_t allocator = tracking_allocator(&tracking);
    tracking_set_scope(&tracking, "json-tests");
    g_allocator = &allocator;

    test_grammar();
    test_bounds();
    test_file();
    test_strings();
    test_numbers();
    test_cursor();
    test_duplicates();
    test_implementation_defined();
    test_writer();
    test_writer_misuse();
    test_writer_round_trip();
    test_framer_lines();
    test_refusals();
    test_cursor_refusals();
    test_framer_content_length();
    test_framer_out();
    test_scan_offsets();
    test_read_strings_past_ascii();
    test_index();

    test_fuzz();

    // JSONTestSuite's test_parsing/, when a clone is pointed at: nst/JSONTestSuite at 1ef36fa01286.
    if (sweep_directory)
    {
        test_sweep(sweep_directory);
    }
    test_watchdog_stop(&watchdog);

    CHECK(tracking_check(&tracking));
    tracking_stats_t stats = tracking_stats(&tracking);
    CHECK(stats.live_count == 0);
    CHECK(stats.canary_failures == 0 && stats.unknown_frees == 0); // a block freed written past its end, or a free of one never given
    if (stats.live_count)
    {
        tracking_report(&tracking, log_level_t::error);
    }
    tracking_free(&tracking);

    printf("pyco-json-tests: %llu check(s), %llu failure(s)\n", (unsigned long long)g_checks, (unsigned long long)g_failures);
    test_peak_memory_print("pyco-json-tests");
    return g_failures ? 1 : 0;
}
