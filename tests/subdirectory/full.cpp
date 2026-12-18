// parent_full: a parent's program on every archive (tests/subdirectory/CMakeLists.txt). Every public header and the
// headers the parent's build generates, under the parent's own flags, and one call into each archive, so each one
// links. It opens no window and asks for no device; check.cmake runs it and wants its one line and exit 0.
#include "pyco_base.h"
#include "pyco_git.h"
#include "pyco_json.h"
#include "pyco_sdl.h"
#include "pyco_svg.h"
#ifndef PYCO_NO_GRAPHICS
#include "parent_shader.h"
#include "pyco_shaders.h"
#endif
#include "parent_icons.h"

#include <stdio.h>
#include <string.h>

using namespace pyco;

static const char SQUARE[] = "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 24 24\"><path d=\"M4 4h16v16H4z\"/></svg>";
static const char MESSAGE[] = "{\"answer\": 42}";

int main(int argument_count, char **arguments)
{
    char spelling[32];
    float64_to_round_trip_string(spelling, sizeof(spelling), 0.1);

    svg::description_t svg_description = {};
    svg_description.source = SQUARE;
    svg::result_t figure = svg::parse(svg_description);
    bool svg_parsed = figure.ok;
    svg::free(&figure);

    json::message_t message = {};
    int32_t answer = 0;
    if (json::open_text(allocator_default(), MESSAGE, strlen(MESSAGE), &message))
    {
        json::cursor_t cursor = json::root(&message);
        string_t key = {};
        if (json::read_object(&cursor) && json::next_key(&cursor, &key))
        {
            json::read_int32(&cursor, &answer);
        }
    }
    json::close(&message);

    bool shader_compiled = true;
    const char *shader_label = "none";
#ifndef PYCO_NO_GRAPHICS
    shaders::compile_description_t shader_description = {};
    shader_description.source = "float4 fragment_main() @target(0) { return float4(1.0, 0.0, 0.0, 1.0); }";
    shader_description.stage = shaders::stage_t::fragment;
    shader_description.target = shaders::target_t::msl;
    shaders::result_t shader = shaders::compile(shader_description);
    shader_compiled = shader.ok;
    shaders::free(&shader);
    shader_label = parent_shader::description().label;
#endif

    // Linked, never started: a git of the machine's own is not this check's business.
    if (argument_count > 1 && strcmp(arguments[1], "--git") == 0)
    {
        git::destroy(git::create());
    }

    int sdl_version = SDL_GetVersion();
    shapes::figure_set_t icons = parent_icons::set();

    printf("parent_full: %s, svg %s, json %d, shader %s (%s), %u icon(s), SDL %d.%d.%d\n", spelling, svg_parsed ? "parsed" : "FAILED",
           answer, shader_compiled ? "compiled" : "FAILED", shader_label, icons.count, SDL_VERSIONNUM_MAJOR(sdl_version),
           SDL_VERSIONNUM_MINOR(sdl_version), SDL_VERSIONNUM_MICRO(sdl_version));
    return svg_parsed && answer == 42 && shader_compiled && icons.count == 1 ? 0 : 1;
}
