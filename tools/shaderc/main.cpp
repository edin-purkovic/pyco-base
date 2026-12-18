// pyco-shaderc - offline driver for the pyco base shader compiler.
//
//   pyco-shaderc input.psl --stage vertex|fragment --target msl|hlsl [-o out] [--reflect out.json]
//   pyco-shaderc input.psl --header out.h [--namespace name] [--label name]
//   pyco-shaderc --keywords out.h
//
// Common: -D NAME[=VALUE], --vertex-entry name, --fragment-entry name, --targets msl,hlsl
//
// The header form is what pyco_add_shaders() drives: it contains both stages for
// every requested target, the resource counts, the uniform structs padded to the
// shader layout (with static_asserts on every offset) and a description() function
// that fills graphics::shader_description_t.

#include "pyco_shaders.h"
#include "../../pyco_base/shaders/internal.h" // --keywords: the compiler's own word tables, so the editor's copy is generated from them and never typed twice
#include "../generated_text.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h> // qsort: --keywords sorts the tables it writes
#include <string.h>

using namespace pyco;

struct options_t
{
    const char *input;
    const char *output;
    const char *reflect;
    const char *header;
    const char *namespace_name;
    const char *label;
    const char *stage;
    const char *target;
    const char *vertex_entry;
    const char *fragment_entry;
    const char *compute_entry;
    bool msl;
    bool hlsl;
    shaders::define_t defines[64];
    uint32_t define_count;
};

static char *_read_file(const char *path)
{
    return filesystem::read_text(allocator_default(), path, nullptr, UINT32_MAX - 1); // the compiler's spans are 32 bits
}

static bool _write_file(const char *path, const char *text, size_t length)
{
    if (!filesystem::write(path, text, length))
    {
        fprintf(stderr, "pyco-shaderc: %s\n", tools::shown(error()));
        return false;
    }
    return true;
}

// Output is built in memory and written in one go, so a failed run leaves no half file.
struct text_t
{
    list_t<char> characters;
    bool refused; // a room refused: nothing more is appended, and the file is not written
};

static void _append(text_t *out, const char *format, ...) PYCO_PRINTF_LIKE(2, 3);
static void _append(text_t *out, const char *format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    va_list copy;
    va_copy(copy, arguments);
    int length = vsnprintf(nullptr, 0, format, copy);
    va_end(copy);
    if (length > 0 && !out->refused)
    {
        if (list_reserve_more(&out->characters, (uint32_t)length + 1))
        {
            vsnprintf(out->characters.data + out->characters.length, (size_t)length + 1, format, arguments);
            out->characters.length += (uint32_t)length;
        }
        else
        {
            out->refused = true;
        }
    }
    va_end(arguments);
}

// `bytes` as a string literal's contents, and as a comment's text: the tools' one rule each (generated_text.h).
static void _append_literal(text_t *out, const char *bytes, size_t length)
{
    out->refused = out->refused || !tools::literal_append(&out->characters, bytes, length); // a byte short is a file not written
}

static void _append_comment(text_t *out, const char *bytes, size_t length)
{
    out->refused = out->refused || !tools::comment_append(&out->characters, bytes, length);
}

static bool _write_text(const char *path, text_t *out)
{
    if (out->refused)
    {
        fprintf(stderr, "pyco-shaderc: the room to build %s was refused: it is not written\n", tools::shown(path));
        list_free(&out->characters);
        return false;
    }
    bool written = _write_file(path, out->characters.data ? out->characters.data : "", out->characters.length);
    list_free(&out->characters);
    return written;
}

static void _usage()
{
    fprintf(stderr,
            "usage: pyco-shaderc input.psl --stage vertex|fragment|compute --target msl|hlsl [-o out] [--reflect out.json]\n"
            "       pyco-shaderc input.psl --header out.h [--namespace name] [--label name] [--targets msl,hlsl]\n"
            "       pyco-shaderc --keywords out.h   (the language's words, for the text module's tokeniser)\n"
            "options: -D NAME[=VALUE]  --vertex-entry name  --fragment-entry name  --compute-entry name\n");
}

static bool _parse_targets(options_t *options, const char *list)
{
    options->msl = false;
    options->hlsl = false;
    const char *cursor = list;
    while (*cursor)
    {
        const char *end = strchr(cursor, ',');
        size_t length = end ? (size_t)(end - cursor) : strlen(cursor);
        if (length == 3 && strncmp(cursor, "msl", 3) == 0)
        {
            options->msl = true;
        }
        else if (length == 4 && strncmp(cursor, "hlsl", 4) == 0)
        {
            options->hlsl = true;
        }
        else
        {
            fprintf(stderr, "pyco-shaderc: unknown target '%s'\n", tools::shown_bytes(cursor, length));
            return false;
        }
        cursor = end ? end + 1 : cursor + length;
    }
    return true;
}

static const char *_stage_name(shaders::stage_t stage) { return stage == shaders::stage_t::vertex ? "vertex" : stage == shaders::stage_t::fragment ? "fragment"
                                                                                                                                                   : "compute"; }
static const char *_target_name(shaders::target_t target) { return target == shaders::target_t::msl ? "msl" : "hlsl"; }

static shaders::result_t _compile(const options_t &options, shaders::stage_t stage, shaders::target_t target, const char *source)
{
    shaders::compile_description_t description = {};
    description.source = source;
    description.name = options.input;
    description.stage = stage;
    description.target = target;
    description.entry_point = stage == shaders::stage_t::vertex ? options.vertex_entry : stage == shaders::stage_t::fragment ? options.fragment_entry
                                                                                                                             : options.compute_entry;
    description.defines = options.defines;
    description.define_count = options.define_count;
    return shaders::compile(description);
}

static void _write_value_type(text_t *out, const shaders::value_type_t &type)
{
    const char *scalar = type.scalar == shaders::scalar_t::boolean ? "bool" : type.scalar == shaders::scalar_t::int32 ? "int"
                                                                          : type.scalar == shaders::scalar_t::uint32  ? "uint"
                                                                          : type.scalar == shaders::scalar_t::float32 ? "float"
                                                                                                                      : "struct";
    _append(out, "{\"scalar\": \"%s\", \"rows\": %u, \"columns\": %u, \"array_count\": %u}", scalar, type.rows, type.columns, type.array_count);
}

static bool _write_reflection(const char *path, const shaders::result_t &result)
{
    text_t builder = {};
    text_t *out = &builder;
    const shaders::reflection_t &reflection = result.reflection;
    _append(out, "{\n  \"stage\": \"%s\",\n  \"entry_point\": \"%s\",\n", _stage_name(reflection.stage), result.entry_point);
    _append(out, "  \"uniform_buffer_slot_count\": %u,\n  \"sampler_slot_count\": %u,\n  \"storage_texture_slot_count\": %u,\n  \"storage_buffer_slot_count\": %u,\n  \"readwrite_storage_texture_slot_count\": %u,\n  \"readwrite_storage_buffer_slot_count\": %u,\n  \"threadgroup_size\": [%u, %u, %u],\n", reflection.uniform_buffer_slot_count, reflection.sampler_slot_count, reflection.storage_texture_slot_count, reflection.storage_buffer_slot_count, reflection.readwrite_storage_texture_slot_count, reflection.readwrite_storage_buffer_slot_count, reflection.threadgroup_size[0], reflection.threadgroup_size[1], reflection.threadgroup_size[2]);
    _append(out, "  \"storage_buffers\": [");
    for (uint32_t buffer_index = 0; buffer_index < reflection.storage_buffer_count; buffer_index++)
    {
        const shaders::storage_buffer_t &buffer = reflection.storage_buffers[buffer_index];
        _append(out, "%s{\"name\": \"%s\", \"slot\": %u, \"readwrite\": %s, \"element_size\": %u, \"element\": ", buffer_index ? ", " : "", buffer.name, buffer.slot, buffer.readwrite ? "true" : "false", buffer.element_size);
        _write_value_type(out, buffer.element);
        _append(out, "}");
    }
    _append(out, "],\n  \"storage_textures\": [");
    for (uint32_t texture_index = 0; texture_index < reflection.storage_texture_count; texture_index++)
    {
        const shaders::storage_texture_t &texture = reflection.storage_textures[texture_index];
        _append(out, "%s{\"name\": \"%s\", \"slot\": %u, \"readwrite\": %s}", texture_index ? ", " : "", texture.name, texture.slot, texture.readwrite ? "true" : "false");
    }
    _append(out, "],\n");
    _append(out, "  \"uniform_blocks\": [\n");
    for (uint32_t block_index = 0; block_index < reflection.uniform_block_count; block_index++)
    {
        const shaders::uniform_block_t &block = reflection.uniform_blocks[block_index];
        _append(out, "    {\"name\": \"%s\", \"slot\": %u, \"size\": %u, \"members\": [\n", block.name, block.slot, block.size);
        for (uint32_t member_index = 0; member_index < block.member_count; member_index++)
        {
            const shaders::uniform_member_t &member = block.members[member_index];
            _append(out, "      {\"name\": \"%s\", \"offset\": %u, \"size\": %u, \"array_stride\": %u, \"type\": ", member.name, member.offset, member.size, member.array_stride);
            _write_value_type(out, member.type);
            _append(out, "}%s\n", member_index + 1 < block.member_count ? "," : "");
        }
        _append(out, "    ]}%s\n", block_index + 1 < reflection.uniform_block_count ? "," : "");
    }
    _append(out, "  ],\n  \"textures\": [");
    for (uint32_t texture_index = 0; texture_index < reflection.texture_count; texture_index++)
    {
        _append(out, "%s{\"name\": \"%s\", \"slot\": %u, \"texel\": ", texture_index ? ", " : "", reflection.textures[texture_index].name, reflection.textures[texture_index].slot);
        _write_value_type(out, reflection.textures[texture_index].texel);
        _append(out, "}");
    }
    _append(out, "],\n  \"samplers\": [");
    for (uint32_t sampler_index = 0; sampler_index < reflection.sampler_count; sampler_index++)
    {
        _append(out, "%s{\"name\": \"%s\", \"slot\": %u}", sampler_index ? ", " : "", reflection.samplers[sampler_index].name, reflection.samplers[sampler_index].slot);
    }
    _append(out, "],\n  \"inputs\": [");
    for (uint32_t input_index = 0; input_index < reflection.input_count; input_index++)
    {
        _append(out, "%s{\"name\": \"%s\", \"location\": %u, \"type\": ", input_index ? ", " : "", reflection.inputs[input_index].name, reflection.inputs[input_index].location);
        _write_value_type(out, reflection.inputs[input_index].type);
        _append(out, "}");
    }
    _append(out, "],\n  \"outputs\": [");
    for (uint32_t output_index = 0; output_index < reflection.output_count; output_index++)
    {
        _append(out, "%s{\"name\": \"%s\", \"target\": %u, \"type\": ", output_index ? ", " : "", reflection.outputs[output_index].name, reflection.outputs[output_index].target);
        _write_value_type(out, reflection.outputs[output_index].type);
        _append(out, "}");
    }
    _append(out, "]\n}\n");
    return _write_text(path, out);
}

// One C string literal per source line, concatenated: readable and under every
// compiler's literal length limit.
static void _write_string_constant(text_t *out, const char *name, const char *text)
{
    _append(out, "    constexpr const char %s[] =\n", name);
    const char *cursor = text;
    while (*cursor)
    {
        const char *line_end = strchr(cursor, '\n');
        size_t length = line_end ? (size_t)(line_end - cursor) : strlen(cursor);
        _append(out, "        \"");
        _append_literal(out, cursor, length); // octal for a control byte, never the greedy \x
        cursor += length;
        if (*cursor == '\n')
        {
            _append(out, "\\n\"\n");
            cursor++;
        }
        else
        {
            _append(out, "\"\n");
        }
    }
    _append(out, "        ;\n");
}

static void _write_stage_counts(text_t *out, const char *stage, const shaders::reflection_t &reflection)
{
    _append(out, "        description.%s.sampler_count = %u;\n", stage, reflection.sampler_slot_count);
    _append(out, "        description.%s.storage_texture_count = %u;\n", stage, reflection.storage_texture_slot_count);
    _append(out, "        description.%s.storage_buffer_count = %u;\n", stage, reflection.storage_buffer_slot_count);
    _append(out, "        description.%s.uniform_buffer_count = %u;\n", stage, reflection.uniform_buffer_slot_count);
}

// ---- reflection as C++ data: the same reflection_t the runtime compiler hands out ----

static void _write_value_type_cpp(text_t *out, const shaders::value_type_t &type)
{
    const char *scalar = type.scalar == shaders::scalar_t::boolean ? "boolean" : type.scalar == shaders::scalar_t::int32   ? "int32"
                                                                             : type.scalar == shaders::scalar_t::uint32    ? "uint32"
                                                                             : type.scalar == shaders::scalar_t::float32   ? "float32"
                                                                             : type.scalar == shaders::scalar_t::structure ? "structure"
                                                                                                                           : "none";
    _append(out, "{pyco::shaders::scalar_t::%s, %u, %u, %u}", scalar, type.rows, type.columns, type.array_count);
}

static void _write_members_cpp(text_t *out, const char *array_name, const shaders::uniform_member_t *members, uint32_t count)
{
    if (!count)
    {
        return;
    }
    _append(out, "    inline pyco::shaders::uniform_member_t %s[] = {\n", array_name);
    for (uint32_t member_index = 0; member_index < count; member_index++)
    {
        const shaders::uniform_member_t &member = members[member_index];
        _append(out, "        {\"%s\", ", member.name);
        _write_value_type_cpp(out, member.type);
        _append(out, ", %u, %u, %u},\n", member.offset, member.size, member.array_stride);
    }
    _append(out, "    };\n");
}

static void _write_reflection_cpp(text_t *out, const char *stage_lower, const char *stage_upper, const shaders::reflection_t &reflection)
{
    char name[128];
    for (uint32_t block_index = 0; block_index < reflection.uniform_block_count; block_index++)
    {
        snprintf(name, sizeof(name), "_%s_block_%u_members", stage_lower, block_index);
        _write_members_cpp(out, name, reflection.uniform_blocks[block_index].members, reflection.uniform_blocks[block_index].member_count);
    }
    if (reflection.uniform_block_count)
    {
        _append(out, "    inline pyco::shaders::uniform_block_t _%s_uniform_blocks[] = {\n", stage_lower);
        for (uint32_t block_index = 0; block_index < reflection.uniform_block_count; block_index++)
        {
            const shaders::uniform_block_t &block = reflection.uniform_blocks[block_index];
            if (block.member_count)
            {
                _append(out, "        {\"%s\", %u, %u, _%s_block_%u_members, %u},\n", block.name, block.slot, block.size, stage_lower, block_index, block.member_count);
            }
            else
            {
                _append(out, "        {\"%s\", %u, %u, nullptr, 0},\n", block.name, block.slot, block.size);
            }
        }
        _append(out, "    };\n");
    }
    if (reflection.texture_count)
    {
        _append(out, "    inline pyco::shaders::sampled_texture_t _%s_textures[] = {", stage_lower);
        for (uint32_t texture_index = 0; texture_index < reflection.texture_count; texture_index++)
        {
            _append(out, "%s{\"%s\", %u, ", texture_index ? ", " : "", reflection.textures[texture_index].name, reflection.textures[texture_index].slot);
            _write_value_type_cpp(out, reflection.textures[texture_index].texel);
            _append(out, "}");
        }
        _append(out, "};\n");
    }
    if (reflection.sampler_count)
    {
        _append(out, "    inline pyco::shaders::resource_t _%s_samplers[] = {", stage_lower);
        for (uint32_t sampler_index = 0; sampler_index < reflection.sampler_count; sampler_index++)
        {
            _append(out, "%s{\"%s\", %u}", sampler_index ? ", " : "", reflection.samplers[sampler_index].name, reflection.samplers[sampler_index].slot);
        }
        _append(out, "};\n");
    }
    for (uint32_t buffer_index = 0; buffer_index < reflection.storage_buffer_count; buffer_index++)
    {
        snprintf(name, sizeof(name), "_%s_storage_%u_members", stage_lower, buffer_index);
        _write_members_cpp(out, name, reflection.storage_buffers[buffer_index].members, reflection.storage_buffers[buffer_index].member_count);
    }
    if (reflection.storage_buffer_count)
    {
        _append(out, "    inline pyco::shaders::storage_buffer_t _%s_storage_buffers[] = {\n", stage_lower);
        for (uint32_t buffer_index = 0; buffer_index < reflection.storage_buffer_count; buffer_index++)
        {
            const shaders::storage_buffer_t &buffer = reflection.storage_buffers[buffer_index];
            _append(out, "        {\"%s\", %u, %s, ", buffer.name, buffer.slot, buffer.readwrite ? "true" : "false");
            _write_value_type_cpp(out, buffer.element);
            if (buffer.member_count)
            {
                _append(out, ", %u, _%s_storage_%u_members, %u},\n", buffer.element_size, stage_lower, buffer_index, buffer.member_count);
            }
            else
            {
                _append(out, ", %u, nullptr, 0},\n", buffer.element_size);
            }
        }
        _append(out, "    };\n");
    }
    if (reflection.storage_texture_count)
    {
        _append(out, "    inline pyco::shaders::storage_texture_t _%s_storage_textures[] = {\n", stage_lower);
        for (uint32_t texture_index = 0; texture_index < reflection.storage_texture_count; texture_index++)
        {
            const shaders::storage_texture_t &texture = reflection.storage_textures[texture_index];
            _append(out, "        {\"%s\", %u, %s, ", texture.name, texture.slot, texture.readwrite ? "true" : "false");
            _write_value_type_cpp(out, texture.texel);
            _append(out, "},\n");
        }
        _append(out, "    };\n");
    }
    if (reflection.input_count)
    {
        _append(out, "    inline pyco::shaders::stage_input_t _%s_inputs[] = {\n", stage_lower);
        for (uint32_t input_index = 0; input_index < reflection.input_count; input_index++)
        {
            _append(out, "        {\"%s\", %u, ", reflection.inputs[input_index].name, reflection.inputs[input_index].location);
            _write_value_type_cpp(out, reflection.inputs[input_index].type);
            _append(out, "},\n");
        }
        _append(out, "    };\n");
    }
    if (reflection.output_count)
    {
        _append(out, "    inline pyco::shaders::stage_output_t _%s_outputs[] = {\n", stage_lower);
        for (uint32_t output_index = 0; output_index < reflection.output_count; output_index++)
        {
            _append(out, "        {\"%s\", %u, ", reflection.outputs[output_index].name, reflection.outputs[output_index].target);
            _write_value_type_cpp(out, reflection.outputs[output_index].type);
            _append(out, "},\n");
        }
        _append(out, "    };\n");
    }
    char blocks[64], textures[64], samplers[64], buffers[64], storage_textures[64], inputs[64], outputs[64];
    snprintf(blocks, sizeof(blocks), reflection.uniform_block_count ? "_%s_uniform_blocks" : "nullptr", stage_lower);
    snprintf(textures, sizeof(textures), reflection.texture_count ? "_%s_textures" : "nullptr", stage_lower);
    snprintf(samplers, sizeof(samplers), reflection.sampler_count ? "_%s_samplers" : "nullptr", stage_lower);
    snprintf(buffers, sizeof(buffers), reflection.storage_buffer_count ? "_%s_storage_buffers" : "nullptr", stage_lower);
    snprintf(storage_textures, sizeof(storage_textures), reflection.storage_texture_count ? "_%s_storage_textures" : "nullptr", stage_lower);
    snprintf(inputs, sizeof(inputs), reflection.input_count ? "_%s_inputs" : "nullptr", stage_lower);
    snprintf(outputs, sizeof(outputs), reflection.output_count ? "_%s_outputs" : "nullptr", stage_lower);
    _append(out, "    inline const pyco::shaders::reflection_t %s_REFLECTION = {pyco::shaders::stage_t::%s, %s, %u, %s, %u, %s, %u, %s, %u, %s, %u, %s, %u, %s, %u, %u, %u, %u, %u, %u, %u, {%u, %u, %u}, %s};\n\n",
            stage_upper, stage_lower, blocks, reflection.uniform_block_count, textures, reflection.texture_count, samplers, reflection.sampler_count, buffers, reflection.storage_buffer_count, storage_textures, reflection.storage_texture_count, inputs, reflection.input_count, outputs, reflection.output_count,
            reflection.uniform_buffer_slot_count, reflection.sampler_slot_count, reflection.storage_texture_slot_count, reflection.storage_buffer_slot_count, reflection.readwrite_storage_texture_slot_count, reflection.readwrite_storage_buffer_slot_count, reflection.threadgroup_size[0], reflection.threadgroup_size[1], reflection.threadgroup_size[2], reflection.record_index ? "true" : "false");
}

static int _header_mode(const options_t &options, const char *source)
{
    // Every entry point of the file from one parse per target.
    bool wanted[2] = {options.msl, options.hlsl};
    shaders::entry_point_t entry_points[3] = {
        {shaders::stage_t::vertex, options.vertex_entry ? options.vertex_entry : "vertex_main", true},
        {shaders::stage_t::fragment, options.fragment_entry ? options.fragment_entry : "fragment_main", true},
        {shaders::stage_t::compute, options.compute_entry ? options.compute_entry : "compute_main", true},
    };
    shaders::program_t programs[2] = {};
    const shaders::result_t *results[3][2] = {}; // [stage][target]
    bool ok = true;
    for (uint32_t target_index = 0; target_index < 2 && ok; target_index++)
    {
        if (!wanted[target_index])
        {
            continue;
        }
        programs[target_index] = shaders::compile_program((shaders::target_t)target_index, {.source = source, .name = options.input, .entry_points = entry_points, .entry_point_count = 3, .defines = options.defines, .define_count = options.define_count});
        if (!programs[target_index].ok)
        {
            tools::print_lines(stderr, programs[target_index].messages);
            ok = false;
            continue;
        }
        for (uint32_t stage_index = 0; stage_index < 3; stage_index++)
        {
            results[stage_index][target_index] = shaders::find_entry(programs[target_index], (shaders::stage_t)stage_index);
        }
    }
    uint32_t primary_target = options.msl ? 0 : 1;
    bool present[3] = {results[0][primary_target] != nullptr, results[1][primary_target] != nullptr, results[2][primary_target] != nullptr};
    bool graphics = present[0] && present[1];
    bool compute = present[2];
    if (ok && !graphics && !compute)
    {
        fprintf(stderr, "pyco-shaderc: '%s' defines neither a vertex + fragment pair nor a compute entry point\n", tools::shown(options.input));
        ok = false;
    }
    if (ok && present[0] != present[1])
    {
        fprintf(stderr, "pyco-shaderc: '%s' defines only one of vertex_main / fragment_main\n", tools::shown(options.input));
        ok = false;
    }
    if (!ok)
    {
        shaders::free(&programs[0]);
        shaders::free(&programs[1]);
        return 1;
    }

    text_t builder = {};
    text_t *out = &builder;
    const char *namespace_name = options.namespace_name ? options.namespace_name : "shader";
    // **The namespace is an identifier as given, or refused**: written into the header, anything else is
    // code there. pyco_add_shaders makes it from the shader's file name (`<name>_shader`), so the words say the way out.
    if (!tools::namespace_valid(namespace_name))
    {
        fprintf(stderr, "pyco-shaderc: the namespace \"%s\" is no C++ namespace (identifiers of [A-Za-z_][A-Za-z0-9_]*, none a keyword or holding __, joined by ::): rename the shader, whose file name pyco_add_shaders makes it from, or give one with --namespace\n",
                tools::shown(namespace_name));
        shaders::free(&programs[0]);
        shaders::free(&programs[1]);
        return 1;
    }
    const char *label = options.label ? options.label : options.input;
    const shaders::result_t &any = graphics ? *results[0][primary_target] : *results[2][primary_target];

    // The file's own name, by the platform's separator: on macOS and Linux `a\b.psl` is one name.
    string_t input_base_name = filesystem::path_file_name(string(options.input));
    // The file's name in a comment, its line ends and a trailing backslash written `?`: a name holds any
    // byte but '/' and NUL, and a newline would end the comment there.
    _append(out, "// generated by pyco-shaderc from ");
    _append_comment(out, input_base_name.data, input_base_name.length);
    _append(out, ". Do not edit.\n#pragma once\n#include \"pyco_shaders.h\" // types only; no link against libpyco-shaders needed\n\nnamespace %s\n{\n", namespace_name);
    if (any.cpp_uniforms && any.cpp_uniforms[0])
    {
        const char *cursor = any.cpp_uniforms;
        while (*cursor)
        {
            const char *end = strchr(cursor, '\n');
            size_t length = end ? (size_t)(end - cursor) : strlen(cursor);
            if (length)
            {
                _append(out, "    %.*s\n", (int)length, cursor);
            }
            else
            {
                _append(out, "\n");
            }
            cursor = end ? end + 1 : cursor + length;
        }
    }
    static const char *STAGE_UPPER[3] = {"VERTEX", "FRAGMENT", "COMPUTE"};
    static const char *STAGE_LOWER[3] = {"vertex", "fragment", "compute"};
    for (uint32_t stage_index = 0; stage_index < 3; stage_index++)
    {
        if (!present[stage_index])
        {
            continue;
        }
        for (uint32_t target_index = 0; target_index < 2; target_index++)
        {
            if (!wanted[target_index])
            {
                continue;
            }
            char name[64];
            snprintf(name, sizeof(name), "%s_%s", STAGE_UPPER[stage_index], target_index == 0 ? "MSL" : "HLSL");
            _write_string_constant(out, name, results[stage_index][target_index]->text);
            _append(out, "\n");
        }
        const char *entry_point = results[stage_index][primary_target]->entry_point;
        _append(out, "    constexpr const char %s_ENTRY_POINT[] = \"", STAGE_UPPER[stage_index]);
        _append_literal(out, entry_point, strlen(entry_point));
        _append(out, "\";\n\n");
        _write_reflection_cpp(out, STAGE_LOWER[stage_index], STAGE_UPPER[stage_index], results[stage_index][primary_target]->reflection);
    }
    if (graphics)
    {
        const shaders::result_t &vertex = *results[0][primary_target];
        const shaders::result_t &fragment = *results[1][primary_target];
        _append(out, "    inline pyco::graphics::shader_description_t description()\n    {\n        pyco::graphics::shader_description_t description = {};\n");
        if (options.msl)
        {
            _append(out, "        description.vertex.msl = {VERTEX_MSL, sizeof(VERTEX_MSL) - 1};\n        description.fragment.msl = {FRAGMENT_MSL, sizeof(FRAGMENT_MSL) - 1};\n");
        }
        if (options.hlsl)
        {
            _append(out, "        description.vertex.hlsl = {VERTEX_HLSL, sizeof(VERTEX_HLSL) - 1};\n        description.fragment.hlsl = {FRAGMENT_HLSL, sizeof(FRAGMENT_HLSL) - 1};\n");
        }
        _append(out, "        description.vertex.entry_point = VERTEX_ENTRY_POINT;\n        description.fragment.entry_point = FRAGMENT_ENTRY_POINT;\n");
        _write_stage_counts(out, "vertex", vertex.reflection);
        if (vertex.reflection.record_index)
        {
            _append(out, "        description.vertex.record_index = true;\n");
        }
        _write_stage_counts(out, "fragment", fragment.reflection);
        _append(out, "        description.label = \"");
        _append_literal(out, label, strlen(label)); // the path as given, or --label: a directory's name holds any byte but '/' and NUL
        _append(out, "\";\n        return description;\n    }\n");
    }
    if (compute)
    {
        const shaders::reflection_t &reflection = results[2][primary_target]->reflection;
        _append(out, "%s    inline pyco::graphics::compute_pipeline_description_t compute_description()\n    {\n        pyco::graphics::compute_pipeline_description_t description = {};\n", graphics ? "\n" : "");
        if (options.msl)
        {
            _append(out, "        description.msl = {COMPUTE_MSL, sizeof(COMPUTE_MSL) - 1};\n");
        }
        if (options.hlsl)
        {
            _append(out, "        description.hlsl = {COMPUTE_HLSL, sizeof(COMPUTE_HLSL) - 1};\n");
        }
        _append(out, "        description.entry_point = COMPUTE_ENTRY_POINT;\n");
        _append(out, "        description.sampler_count = %u;\n", reflection.sampler_slot_count);
        _append(out, "        description.readonly_storage_texture_count = %u;\n", reflection.storage_texture_slot_count);
        _append(out, "        description.readonly_storage_buffer_count = %u;\n", reflection.storage_buffer_slot_count);
        _append(out, "        description.readwrite_storage_texture_count = %u;\n", reflection.readwrite_storage_texture_slot_count);
        _append(out, "        description.readwrite_storage_buffer_count = %u;\n", reflection.readwrite_storage_buffer_slot_count);
        _append(out, "        description.uniform_buffer_count = %u;\n", reflection.uniform_buffer_slot_count);
        _append(out, "        description.threadgroup_size[0] = %u;\n        description.threadgroup_size[1] = %u;\n        description.threadgroup_size[2] = %u;\n", reflection.threadgroup_size[0], reflection.threadgroup_size[1], reflection.threadgroup_size[2]);
        _append(out, "        description.label = \"");
        _append_literal(out, label, strlen(label)); // the path as given, or --label: a directory's name holds any byte but '/' and NUL
        _append(out, "\";\n        return description;\n    }\n");
    }
    _append(out, "} // namespace %s\n", namespace_name);
    bool written = _write_text(options.header, out);
    shaders::free(&programs[0]);
    shaders::free(&programs[1]);
    return written ? 0 : 1;
}

// ---- --keywords: the language's own words, for the text module ---------------------------
// libpyco-base cannot link libpyco-shaders (this tool links the compiler, which links pyco base),
// so `text::language_psl()` reads a committed header instead - written here from the compiler's
// own tables and checked against them by a pyco-shaders-tests case.

static int _compare_words(const void *first, const void *second)
{
    return strcmp(*(const char *const *)first, *(const char *const *)second);
}

static void _append_words(text_t *out, const char *name, const char **words, uint32_t count)
{
    qsort(words, count, sizeof(const char *), _compare_words); // sorted: spec_tokenize searches them by bisection
    _append(out, "        static const char *const %s[] = {\n", name);
    for (uint32_t index = 0; index < count; index++)
    {
        _append(out, "            \"");
        _append_literal(out, words[index], strlen(words[index]));
        _append(out, "\",\n");
    }
    _append(out, "        };\n\n");
}

static int _keywords_mode(const char *path)
{
    constexpr uint32_t MAXIMUM_WORDS = 512;
    const char *words[MAXIMUM_WORDS];
    text_t out = {};
    _append(&out,
            "// generated by pyco-shaderc --keywords. Do not edit.\n"
            "//\n"
            "// The pyco base shader language's own words, sorted for the binary search\n"
            "// text::spec_tokenize does: what text::language_psl() colors. libpyco-base cannot link\n"
            "// libpyco-shaders, so this header is generated by the manual target and committed,\n"
            "// exactly as pyco_base/src/ui/ui_shader.h is:\n"
            "//\n"
            "//     cmake --build --preset debug --target pyco-psl-keywords\n"
            "//\n"
            "// A pyco-shaders-tests case checks it against the compiler's own tables, so the two\n"
            "// cannot drift.\n"
            "#pragma once\n\n"
            "namespace pyco\n{\n    namespace text\n    {\n");

    uint32_t count = 0;
    const char *const *table = pyco::shaders::_keywords(&count);
    uint32_t written = 0;
    for (uint32_t index = 0; index < count && written < MAXIMUM_WORDS; index++)
    {
        words[written++] = table[index];
    }
    _append_words(&out, "PSL_KEYWORDS", words, written);

    written = 0;
    table = pyco::shaders::_type_names(&count);
    for (uint32_t index = 0; index < count && written < MAXIMUM_WORDS; index++)
    {
        words[written++] = table[index];
    }
    table = pyco::shaders::_resource_type_names(&count);
    for (uint32_t index = 0; index < count && written < MAXIMUM_WORDS; index++)
    {
        words[written++] = table[index]; // a resource type is a type name like any other to an editor
    }
    _append_words(&out, "PSL_TYPES", words, written);

    written = 0;
    const pyco::shaders::intrinsic_t *intrinsics = pyco::shaders::_intrinsic_table(&count);
    for (uint32_t index = 0; index < count && written < MAXIMUM_WORDS; index++)
    {
        words[written++] = intrinsics[index].name;
    }
    _append_words(&out, "PSL_FUNCTIONS", words, written);

    written = 0;
    table = pyco::shaders::_constants(&count);
    for (uint32_t index = 0; index < count && written < MAXIMUM_WORDS; index++)
    {
        words[written++] = table[index];
    }
    _append_words(&out, "PSL_CONSTANTS", words, written);

    _append(&out, "    } // namespace text\n} // namespace pyco\n");
    return _write_text(path, &out) ? 0 : 1;
}

int main(int argument_count, char **arguments)
{
    options_t options = {};
    options.msl = true;
    options.hlsl = true;
    for (int argument_index = 1; argument_index < argument_count; argument_index++)
    {
        const char *argument = arguments[argument_index];
        const char *next = argument_index + 1 < argument_count ? arguments[argument_index + 1] : nullptr;
        if (strcmp(argument, "--keywords") == 0 && next)
        {
            return _keywords_mode(arguments[++argument_index]); // no input file: the words are the compiler's own
        }
        else if (strcmp(argument, "-o") == 0 && next)
        {
            options.output = arguments[++argument_index];
        }
        else if (strcmp(argument, "--reflect") == 0 && next)
        {
            options.reflect = arguments[++argument_index];
        }
        else if (strcmp(argument, "--header") == 0 && next)
        {
            options.header = arguments[++argument_index];
        }
        else if (strcmp(argument, "--namespace") == 0 && next)
        {
            options.namespace_name = arguments[++argument_index];
        }
        else if (strcmp(argument, "--label") == 0 && next)
        {
            options.label = arguments[++argument_index];
        }
        else if (strcmp(argument, "--stage") == 0 && next)
        {
            options.stage = arguments[++argument_index];
        }
        else if (strcmp(argument, "--target") == 0 && next)
        {
            options.target = arguments[++argument_index];
        }
        else if (strcmp(argument, "--targets") == 0 && next)
        {
            if (!_parse_targets(&options, arguments[++argument_index]))
            {
                return 2;
            }
        }
        else if (strcmp(argument, "--vertex-entry") == 0 && next)
        {
            options.vertex_entry = arguments[++argument_index];
        }
        else if (strcmp(argument, "--fragment-entry") == 0 && next)
        {
            options.fragment_entry = arguments[++argument_index];
        }
        else if (strcmp(argument, "--compute-entry") == 0 && next)
        {
            options.compute_entry = arguments[++argument_index];
        }
        else if (strncmp(argument, "-D", 2) == 0)
        {
            const char *define = argument[2] ? argument + 2 : (next ? arguments[++argument_index] : "");
            if (options.define_count == PYCO_COUNT_OF(options.defines))
            {
                fprintf(stderr, "pyco-shaderc: too many defines\n");
                return 2;
            }
            char *copy = strdup(define);
            char *equals = strchr(copy, '=');
            if (equals)
            {
                *equals = 0;
            }
            options.defines[options.define_count].name = copy;
            options.defines[options.define_count].value = equals ? equals + 1 : "1";
            options.define_count++;
        }
        else if (argument[0] == '-')
        {
            fprintf(stderr, "pyco-shaderc: unknown option '%s'\n", tools::shown(argument));
            _usage();
            return 2;
        }
        else if (!options.input)
        {
            options.input = argument;
        }
        else
        {
            fprintf(stderr, "pyco-shaderc: only one input file\n");
            return 2;
        }
    }
    if (!options.input)
    {
        _usage();
        return 2;
    }
    char *source = _read_file(options.input);
    if (!source)
    {
        fprintf(stderr, "pyco-shaderc: cannot read '%s'\n", tools::shown(options.input));
        return 1;
    }
    if (options.header)
    {
        return _header_mode(options, source);
    }

    if (!options.stage || !options.target)
    {
        _usage();
        return 2;
    }
    shaders::stage_t stage;
    if (strcmp(options.stage, "vertex") == 0)
    {
        stage = shaders::stage_t::vertex;
    }
    else if (strcmp(options.stage, "fragment") == 0)
    {
        stage = shaders::stage_t::fragment;
    }
    else if (strcmp(options.stage, "compute") == 0)
    {
        stage = shaders::stage_t::compute;
    }
    else
    {
        fprintf(stderr, "pyco-shaderc: unknown stage '%s'\n", tools::shown(options.stage));
        return 2;
    }
    shaders::target_t target;
    if (strcmp(options.target, "msl") == 0)
    {
        target = shaders::target_t::msl;
    }
    else if (strcmp(options.target, "hlsl") == 0)
    {
        target = shaders::target_t::hlsl;
    }
    else
    {
        fprintf(stderr, "pyco-shaderc: unknown target '%s'\n", tools::shown(options.target));
        return 2;
    }
    shaders::result_t result = _compile(options, stage, target, source);
    if (!result.ok)
    {
        tools::print_lines(stderr, result.messages);
        return 1;
    }
    if (options.output)
    {
        if (!_write_file(options.output, result.text, result.text_length))
        {
            return 1;
        }
    }
    else
    {
        fputs(result.text, stdout);
    }
    if (options.reflect && !_write_reflection(options.reflect, result))
    {
        return 1;
    }
    shaders::free(&result);
    PYCO_UNUSED(_target_name);
    return 0;
}
