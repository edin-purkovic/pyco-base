// document - pyco base's text format (.pdoc). Headless, exit 0 on pass.
//
// Part one, the DOM: loads scene.pdoc, reads records with the built-in readers and a custom
// vertex reader written with the same machinery, changes one value, saves to the preferences
// directory, reloads and checks that the file differs from the original by that one line;
// validates the scene against scene_schema.pdoc, then against three deliberate mistakes.
//
// Part two, streaming: appends a sensor log of many records (`document::append`, one record
// at a time, never a whole document in memory), streams it back with a cursor, locates one
// sensor's record by name, seeks to it, and sums a column over the whole file on every core
// with jobs::parallel_for over byte ranges - each job seeks to its range and stops at the
// first record past it, so every record is visited exactly once.
//
//   document                 runs both parts; --records N sets the log size (default 100000)

#include "pyco_base.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using namespace pyco;

// ---- a custom type: the same code the header's read_vector3 is made of -----------------------

struct vertex_t
{
    vector3_t position;
    vector2_t texcoord;
};

static bool read_vertex(document::reader_t *reader, vertex_t *vertex)
{
    vertex_t result;
    if (!document::read_vector3(reader, &result.position) || !document::read_vector2(reader, &result.texcoord))
    {
        return false;
    }
    *vertex = result;
    return true;
}

static bool read_vertices(const document::record_t &record, list_t<vertex_t> *vertices)
{
    const document::entry_t *attribute = document::find(record, string("vertices"));
    if (attribute == nullptr)
    {
        return false;
    }
    if (!list_reserve(vertices, document::line_count(*attribute)))
    {
        return false; // refused, as a bad row is: the caller says the mesh could not be read
    }
    for (uint32_t row = 0; row < document::line_count(*attribute); row++)
    {
        document::reader_t reader = document::read_line(*attribute, row);
        vertex_t vertex;
        if (!read_vertex(&reader, &vertex) || !document::read_end(&reader))
        {
            return false;
        }
        list_push_reserved(vertices) = vertex; // within the room reserved above
    }
    return true;
}

static void write_vertex(document::writer_t *writer, const vertex_t &vertex)
{
    document::write_vector3(writer, vertex.position);
    document::write_vector2(writer, vertex.texcoord);
}

// ---- part one: the DOM -------------------------------------------------------------------------

static uint32_t count_differing_lines(const char *first, const char *second)
{
    uint32_t differing = 0;
    while (*first || *second)
    {
        const char *first_end = strchr(first, '\n');
        const char *second_end = strchr(second, '\n');
        size_t first_length = first_end ? (size_t)(first_end - first) : strlen(first);
        size_t second_length = second_end ? (size_t)(second_end - second) : strlen(second);
        if (first_length != second_length || memcmp(first, second, first_length) != 0)
        {
            differing++;
        }
        first += first_length + (first_end ? 1 : 0);
        second += second_length + (second_end ? 1 : 0);
    }
    return differing;
}

static bool scene_part(allocator_t *allocator, const char *preferences)
{
    char *scene_path = filesystem::path_join(allocator, string(DOCUMENT_EXAMPLE_DIRECTORY), string("scene.pdoc"));
    document::document_t scene = {};
    if (!document::load(allocator, scene_path, &scene))
    {
        log_error("document: %s", error());
        return false;
    }
    log_info("document: loaded %s: %u record(s)", scene_path, scene.records.length);

    // records by type, in file order; references resolved by name
    for (document::record_t *node = document::find_next(&scene, string("node"), nullptr); node; node = document::find_next(&scene, string("node"), node))
    {
        vector3_t position = {};
        document::read_vector3(*node, string("position"), &position); // optional: untouched when missing
        string_t parent = string("");
        document::read_identifier(*node, string("parent"), &parent);
        log_info("document:   node %.*s  parent %.*s  position %g, %g, %g", (int)node->name.length, node->name.data, (int)parent.length, parent.data, position.x, position.y, position.z);
    }

    // the custom reader over a block
    document::record_t *quad = document::find(&scene, string("mesh"), string("quad"));
    list_t<vertex_t> vertices = {};
    list_init(&vertices, allocator);
    bool ok = quad && read_vertices(*quad, &vertices);
    if (!ok)
    {
        log_error("document: %s", error());
    }
    else
    {
        log_info("document:   mesh quad: %u vertices, the last at %g, %g, %g uv %g, %g", vertices.length, vertices.data[3].position.x, vertices.data[3].position.y, vertices.data[3].position.z, vertices.data[3].texcoord.x, vertices.data[3].texcoord.y);
    }

    // bytes: the inline / rows form is the format's business, not the reader's
    document::record_t *john = document::find(&scene, string("entry"), string("John Smith"));
    uint8_t *photo = nullptr;
    size_t photo_size = 0;
    if (john && document::read_bytes(*john, string("photo"), allocator, &photo, &photo_size))
    {
        log_info("document:   entry \"John Smith\": photo is %zu bytes (a PNG: %s)", photo_size, photo_size > 8 && memcmp(photo, "\x89PNG", 4) == 0 ? "yes" : "no");
        free(allocator, photo, photo_size + 1);
    }
    else
    {
        ok = false;
        log_error("document: %s", error());
    }

    // change one value, save, reload: the file differs by one line
    char *original = document::write(allocator, scene);
    document::record_t *light = document::find(&scene, string("node"), string("light_01"));
    if (light)
    {
        document::write_vector3(light, string("position"), {1.5f, 2.0f, 0.5f});
    }
    char *saved_path = filesystem::path_join(allocator, string(preferences), string("scene.pdoc"));
    ok = ok && light && document::save(scene, saved_path);
    document::document_t reloaded = {};
    ok = ok && document::load(allocator, saved_path, &reloaded);
    if (ok)
    {
        char *changed = document::write(allocator, reloaded);
        uint32_t differing = count_differing_lines(original, changed);
        vector3_t position = {};
        document::record_t *reloaded_light = document::find(&reloaded, string("node"), string("light_01"));
        ok = reloaded_light && document::read_vector3(*reloaded_light, string("position"), &position) && position.x == 1.5f && differing == 1;
        log_info("document:   saved to %s, reloaded: %u line(s) differ from the original, light_01.position.x = %g", saved_path, differing, position.x);
        free(allocator, changed);
    }
    else
    {
        log_error("document: %s", error());
    }

    // the schema: what the scene may contain, loaded from its .pdoc twin; the same one built from
    // code would be schema_add_type / schema_add_field. validate() lists every problem.
    char *schema_path = filesystem::path_join(allocator, string(DOCUMENT_EXAMPLE_DIRECTORY), string("scene_schema.pdoc"));
    document::schema_t schema = {};
    list_t<document::problem_t> problems = {};
    list_init(&problems, allocator);
    if (ok && document::schema_load(allocator, schema_path, &schema))
    {
        ok = document::validate(scene, schema, &problems);
        log_info("document:   validated against %s: %u type(s), %u problem(s)", schema_path, schema.types.length, problems.length);
        for (uint32_t problem_index = 0; problem_index < problems.length; problem_index++)
        {
            char text[LOG_BUFFER_SIZE];
            document::problem_format(problems.data[problem_index], text, sizeof(text)); // its place, then its words
            log_error("document:     %s", text);
        }
        // three mistakes on purpose: a typo in a key, a value of the wrong kind, a reference to nothing
        document::write_text(light, string("positon"), string("oops"));
        document::write_identifier(light, string("color"), string("red"));
        document::write_identifier(light, string("parent"), string("rooot"));
        document::free_problems(allocator, &problems); // a problem owns its message: list_clear would leak them
        document::validate(scene, schema, &problems);
        ok = ok && problems.length == 3;
        log_info("document:   with three mistakes: %u problem(s)", problems.length);
        for (uint32_t problem_index = 0; problem_index < problems.length; problem_index++)
        {
            char text[LOG_BUFFER_SIZE];
            document::problem_format(problems.data[problem_index], text, sizeof(text));
            log_info("document:     %s", text);
        }
        document::remove(light, string("positon"));
        document::write_color(light, string("color"), {1, 0.9f, 0.8f, 1});
        document::write_identifier(light, string("parent"), string("root"));
        // a default from the schema when the key is absent
        document::record_t *root = document::find(&scene, string("node"), string("root"));
        document::reader_t reader = document::read(schema, *root, string("position"));
        vector3_t root_position;
        ok = ok && root && reader.missing && !reader.failed && document::read_vector3(&reader, &root_position) && root_position.x == 0;
    }
    else
    {
        ok = false;
        log_error("document: %s", error());
    }
    document::free_problems(allocator, &problems);
    document::schema_destroy(&schema);
    free(allocator, schema_path);

    // the mesh written back through the custom writer reads the same
    if (ok)
    {
        document::writer_t writer = document::write(quad, string("vertices"));
        for (uint32_t vertex_index = 0; vertex_index < vertices.length; vertex_index++)
        {
            write_vertex(&writer, vertices.data[vertex_index]);
            document::write_line(&writer);
        }
        document::write_end(&writer);
        list_t<vertex_t> again = {};
        list_init(&again, allocator);
        ok = read_vertices(*quad, &again) && again.length == vertices.length && memcmp(again.data, vertices.data, vertices.length * sizeof(vertex_t)) == 0;
        list_free(&again);
    }

    free(allocator, original);
    free(allocator, saved_path);
    free(allocator, scene_path);
    list_free(&vertices);
    document::destroy(&reloaded);
    document::destroy(&scene);
    return ok;
}

// ---- part two: a sensor log too big to want in memory --------------------------------------------

constexpr uint32_t SENSOR_COUNT = 64;
constexpr uint32_t ROWS_PER_RECORD = 12;

// temperature of sensor `sensor` at record `index`, row `row`: reproducible, so the sums can be checked
static float32_t temperature(uint32_t index, uint32_t row) { return 15.0f + (float32_t)((index * 7 + row * 3) % 200) / 10.0f; }

static bool append_log(allocator_t *allocator, const char *path, uint32_t record_count, float64_t *expected_sum)
{
    filesystem::file_t file = filesystem::open(path, filesystem::file_mode_t::write);
    if (!filesystem::is_open(file))
    {
        return false;
    }
    document::document_t scratch = {};
    document::init(allocator, &scratch);
    document::record_t *record = nullptr;
    char name[32];
    float64_t sum = 0;
    for (uint32_t index = 0; index < record_count; index++)
    {
        if (index % 4096 == 0) // the scratch arena keeps replaced values until destroy(): start over now and then
        {
            document::destroy(&scratch);
            document::init(allocator, &scratch);
            record = nullptr;
        }
        snprintf(name, sizeof(name), "sensor_%02u", index % SENSOR_COUNT);
        if (!record)
        {
            record = document::add(&scratch, string("samples"), string(name));
            if (!record)
            {
                filesystem::close(file);
                document::destroy(&scratch);
                return false; // said by add
            }
        }
        else
        {
            record->name = string(name); // the record is rebuilt in place; name points at our buffer until append() has written it
            record->source = {};
        }
        document::write_uint32(record, string("day"), index / (SENSOR_COUNT * 24));
        document::write_uint32(record, string("hour"), (index / SENSOR_COUNT) % 24);
        document::writer_t writer = document::write(record, string("rows"));
        for (uint32_t row = 0; row < ROWS_PER_RECORD; row++)
        {
            document::write_uint32(&writer, row * 5);
            document::write_float32(&writer, temperature(index, row));
            document::write_float32(&writer, 0.5f + (float32_t)(row % 5) / 10.0f);
            document::write_line(&writer);
            sum += temperature(index, row);
        }
        document::write_end(&writer);
        if (!document::append(file, *record))
        {
            filesystem::close(file);
            document::destroy(&scratch);
            return false;
        }
    }
    document::destroy(&scratch);
    filesystem::close(file);
    *expected_sum = sum;
    return true;
}

// sums the temperature column of one record; false on a malformed row
static bool sum_record(const document::record_t &record, float64_t *sum, uint32_t *rows)
{
    const document::entry_t *attribute = document::find(record, string("rows"));
    if (!attribute)
    {
        return false;
    }
    for (uint32_t row = 0; row < document::line_count(*attribute); row++)
    {
        document::reader_t reader = document::read_line(*attribute, row);
        uint32_t minute;
        float32_t temperature_value;
        float32_t humidity;
        if (!document::read_uint32(&reader, &minute) || !document::read_float32(&reader, &temperature_value) || !document::read_float32(&reader, &humidity) || !document::read_end(&reader))
        {
            return false;
        }
        *sum += temperature_value;
        (*rows)++;
    }
    return true;
}

struct split_t
{
    allocator_t *allocator;
    const char *path;
    uint64_t size;
    uint32_t range_count;
    float64_t *sums;   // per range
    uint32_t *records; // per range
    atomic_int32_t failed;
};

static void sum_range(void *user_data, uint32_t begin, uint32_t end, uint32_t worker_index)
{
    PYCO_UNUSED(worker_index);
    split_t *split = (split_t *)user_data;
    for (uint32_t range_index = begin; range_index < end; range_index++)
    {
        uint64_t range_begin = split->size * range_index / split->range_count;
        uint64_t range_end = split->size * (range_index + 1) / split->range_count;
        document::cursor_t cursor = {};
        if (!document::open(split->allocator, split->path, &cursor) || !document::seek(&cursor, range_begin))
        {
            atomic_store(&split->failed, 1);
            document::close(&cursor);
            return;
        }
        float64_t sum = 0;
        uint32_t count = 0;
        document::record_t *record = nullptr;
        while (document::next(&cursor, &record) && record->offset < range_end)
        {
            uint32_t rows = 0;
            if (!sum_record(*record, &sum, &rows))
            {
                atomic_store(&split->failed, 1);
                break;
            }
            count++;
        }
        if (cursor.failed)
        {
            atomic_store(&split->failed, 1);
        }
        document::close(&cursor);
        split->sums[range_index] = sum;
        split->records[range_index] = count;
    }
}

static bool stream_part(allocator_t *allocator, const char *preferences, uint32_t record_count)
{
    char *log_path = filesystem::path_join(allocator, string(preferences), string("sensors.pdoc"));
    float64_t expected_sum = 0;
    float64_t started = now();
    if (!append_log(allocator, log_path, record_count, &expected_sum))
    {
        log_error("document: %s", error());
        free(allocator, log_path);
        return false;
    }
    filesystem::path_info_t info = {};
    filesystem::info(log_path, &info);
    log_info("document: appended %u record(s), %.1f MB, to %s in %.2f s", record_count, (float64_t)info.size / (1024.0 * 1024.0), log_path, now() - started);

    // stream it: one record in memory at a time
    started = now();
    document::cursor_t cursor = {};
    bool ok = document::open(allocator, log_path, &cursor);
    float64_t serial_sum = 0;
    uint32_t serial_records = 0;
    uint32_t serial_rows = 0;
    document::record_t *record = nullptr;
    while (ok && document::next(&cursor, &record))
    {
        ok = sum_record(*record, &serial_sum, &serial_rows);
        serial_records++;
    }
    ok = ok && !cursor.failed && serial_records == record_count;
    float64_t serial_seconds = now() - started;
    log_info("document: streamed %u record(s), %u rows in %.2f s (%.0f MB/s); temperature sum %.1f (expected %.1f)", serial_records, serial_rows, serial_seconds, (float64_t)info.size / (1024.0 * 1024.0) / serial_seconds, serial_sum, expected_sum);
    ok = ok && serial_sum == expected_sum;

    // locate one sensor's last record: a scan, then seek to it and read only that record
    uint64_t offset = 0;
    document::seek(&cursor, 0);
    uint64_t found = 0;
    uint32_t hits = 0;
    started = now();
    while (document::locate(&cursor, string("samples"), string("sensor_07"), &offset))
    {
        found = offset;
        hits++;
        document::next(&cursor, &record); // step over it
    }
    float64_t locate_seconds = now() - started;
    ok = ok && hits == record_count / SENSOR_COUNT + (7 < record_count % SENSOR_COUNT ? 1 : 0);
    ok = ok && document::seek(&cursor, found) && document::next(&cursor, &record) && record->offset == found && string_equals(record->name, string("sensor_07"));
    uint32_t day = 0;
    if (ok)
    {
        document::read_uint32(*record, string("day"), &day);
    }
    log_info("document: sensor_07 has %u record(s), scanned in %.2f s; seek(%llu) lands on its last one (day %u)", hits, locate_seconds, (unsigned long long)found, day);
    document::close(&cursor);

    // the whole file on every core: byte ranges, each job seeks in and stops at the first record past its range
    jobs::context_t jobs = jobs::create({.name = "document", .allocator = allocator});
    uint32_t range_count = jobs::worker_count(jobs) * 4;
    split_t split = {};
    split.allocator = allocator;
    split.path = log_path;
    split.size = info.size;
    split.range_count = range_count;
    split.sums = allocate_array<float64_t>(allocator, range_count);
    split.records = allocate_array<uint32_t>(allocator, range_count);
    started = now();
    jobs::parallel_for(jobs, range_count, 1, sum_range, &split);
    float64_t parallel_seconds = now() - started;
    float64_t parallel_sum = 0;
    uint32_t parallel_records = 0;
    for (uint32_t range_index = 0; range_index < range_count; range_index++)
    {
        parallel_sum += split.sums[range_index];
        parallel_records += split.records[range_index];
    }
    ok = ok && atomic_load(&split.failed) == 0 && parallel_records == record_count && parallel_sum == expected_sum;
    log_info("document: %u range(s) on %u worker(s) + main: %u record(s) in %.2f s (%.1fx), temperature sum %.1f", range_count, jobs::worker_count(jobs), parallel_records, parallel_seconds, serial_seconds / parallel_seconds, parallel_sum);
    free(allocator, split.sums, sizeof(float64_t) * range_count);
    free(allocator, split.records, sizeof(uint32_t) * range_count);
    jobs::destroy(jobs);
    filesystem::remove(log_path); // generated, and big
    free(allocator, log_path);
    return ok;
}

int main(int argument_count, char **arguments)
{
    uint32_t record_count = 100000;
    for (int argument_index = 1; argument_index < argument_count; argument_index++)
    {
        if (strcmp(arguments[argument_index], "--records") == 0 && argument_index + 1 < argument_count)
        {
            record_count = (uint32_t)atoi(arguments[++argument_index]);
        }
    }

    tracking_allocator_t tracking = {};
    tracking_init(&tracking, {});
    allocator_t allocator = tracking_allocator(&tracking);
    tracking_set_scope(&tracking, "document");

    char *preferences = filesystem::preferences_path(&allocator, "pyco", "document");
    if (!preferences)
    {
        log_error("document: %s", error());
        return 1;
    }
    bool ok = scene_part(&allocator, preferences);
    ok = stream_part(&allocator, preferences, record_count) && ok;
    free(&allocator, preferences);

    ok = tracking_check(&tracking) && ok;
    tracking_stats_t stats = tracking_stats(&tracking);
    if (stats.live_count)
    {
        tracking_report(&tracking, log_level_t::error);
        ok = false;
    }
    tracking_free(&tracking);
    log_info("document: %s", ok ? "pass" : "FAIL");
    return ok ? 0 : 1;
}
