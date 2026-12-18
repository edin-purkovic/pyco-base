// shaders.cpp - the public entry points: compile(), compile_program(), free(), make_shader(), plus the
// helpers shared by the passes (diagnostics, arena, output buffer) and reflection.

#include "internal.h"
#include <stdio.h>

namespace pyco
{
    namespace shaders
    {
        // ---- shared helpers --------------------------------------------------------

        // **The module's allocations are asked**: the first refusal is said once, at 1:1, and the compile
        // fails; _error says nothing after it, so that one line is the compile's whole answer.
        void _compiler_not_held(compiler_t *compiler)
        {
            if (!compiler->not_held)
            {
                location_t location = {1, 1};
                _error(compiler, location, "the shader could not be held");
                compiler->not_held = true;
            }
        }

        // The compiled text's room refused: said once, nothing more written, and the entry fails - a
        // text one character short is another shader, never handed out. An entry's own: the module was held, and the
        // program's next entry is emitted afresh, as a text past its bound is (`output_too_large`).
        void _compiled_not_held(compiler_t *compiler)
        {
            if (!compiler->output_not_held)
            {
                location_t location = compiler->entry ? compiler->entry->location : location_t{1, 1};
                _error(compiler, location, "the compiled shader could not be held");
                compiler->output_not_held = true;
            }
        }

        void *_arena_zeroed(compiler_t *compiler, size_t size)
        {
            void *memory = allocate_zeroed(compiler->allocator, size);
            if (!memory)
            {
                _compiler_not_held(compiler);
            }
            return memory;
        }

        string_t _intern(compiler_t *compiler, string_t text)
        {
            char *copy = (char *)allocate(compiler->allocator, (size_t)text.length + 1, 1); // the sum in size_t: never 0 for 2^32 - 1
            if (!copy)
            {
                _compiler_not_held(compiler);
                return {};
            }
            if (text.length)
            {
                memcpy(copy, text.data, text.length);
            }
            copy[text.length] = 0;
            return {copy, text.length};
        }

        // The line is made at its length in the messages: the name in front of the words is the caller's -
        // a path, of any length - and a fixed buffer cut the words after a long one (and the copy then read past it).
        void _error(compiler_t *compiler, location_t location, const char *format, ...)
        {
            compiler->error_count++;
            if (compiler->not_held)
            {
                return; // the refusal was said: what was made after it is no shader's to report on
            }
            va_list arguments;
            va_start(arguments, format);
            va_list measure;
            va_copy(measure, arguments);
            int words = vsnprintf(nullptr, 0, format, measure);
            va_end(measure);
            int place = snprintf(nullptr, 0, "%s:%u:%u: error: ", compiler->name, location.line, location.column);
            if (words >= 0 && place >= 0)
            {
                uint32_t at = compiler->messages.length;
                uint64_t needed = (uint64_t)at + (uint64_t)place + (uint64_t)words + 1; // the line and its '\n', summed in 64 bits
                if (needed > MAXIMUM_SHADER_MESSAGES_BYTES)
                {
                    compiler->messages_past_bound++; // not kept, and said by the count's line where the messages are handed out
                }
                else if (!list_resize(&compiler->messages, (uint32_t)needed))
                {
                    compiler->messages_dropped++; // the count says an error was had, and where the messages are handed out it is said
                }
                else
                {
                    char *out = compiler->messages.data + at;
                    snprintf(out, (size_t)place + 1, "%s:%u:%u: error: ", compiler->name, location.line, location.column);
                    vsnprintf(out + place, (size_t)words + 1, format, arguments); // its terminator lands where the '\n' goes
                    out[place + words] = '\n';
                }
            }
            va_end(arguments);
        }

        // **The compiled text is held to MAXIMUM_COMPILED_TEXT_BYTES**, whichever text is being made - the
        // MSL or HLSL, or the C++ declarations: HLSL's zero initializer writes a zero for every scalar of a declaration,
        // so 2,821 bytes of source made 12.6 MB. Past the bound the compile is refused once, at the entry point, and
        // nothing more is written.
        static void _output_too_large(compiler_t *compiler)
        {
            compiler->output_too_large = true;
            location_t location = compiler->entry ? compiler->entry->location : location_t{1, 1};
            _error(compiler, location, "the compiled shader grows past %u bytes", MAXIMUM_COMPILED_TEXT_BYTES);
        }

        // Nothing more is written once the text is past its bound or a room for it was refused: each is said once.
        static bool _output_stopped(const compiler_t *compiler) { return compiler->output_too_large || compiler->output_not_held; }

        static void _output_character(compiler_t *compiler, char character)
        {
            if (_output_stopped(compiler))
            {
                return;
            }
            if (compiler->output.length >= MAXIMUM_COMPILED_TEXT_BYTES)
            {
                _output_too_large(compiler);
                return;
            }
            if (!list_push(&compiler->output, character))
            {
                _compiled_not_held(compiler); // never the character let go and the text handed out ok without it
            }
        }

        void _output(compiler_t *compiler, const char *text)
        {
            while (*text && !_output_stopped(compiler))
            {
                _output_character(compiler, *text++);
            }
        }

        void _output_string(compiler_t *compiler, string_t text)
        {
            for (uint32_t character_index = 0; character_index < text.length && !_output_stopped(compiler); character_index++)
            {
                _output_character(compiler, text.data[character_index]);
            }
        }

        // `text` as a `//` line comment's text, through pyco base's one rule (`string_to_comment`): its
        // room asked and bounded as a character's is, the byte before it the output's last.
        void _output_comment(compiler_t *compiler, string_t text)
        {
            if (_output_stopped(compiler) || !text.length)
            {
                return;
            }
            uint64_t length = (uint64_t)compiler->output.length + text.length;
            if (length > MAXIMUM_COMPILED_TEXT_BYTES)
            {
                _output_too_large(compiler);
                return;
            }
            if (!list_reserve(&compiler->output, (uint32_t)length + 1)) // and its terminator, not counted
            {
                _compiled_not_held(compiler);
                return;
            }
            char before = compiler->output.length ? compiler->output.data[compiler->output.length - 1] : 0;
            string_to_comment(text.data, text.length, before, compiler->output.data + compiler->output.length, (size_t)text.length + 1); // the room just reserved
            compiler->output.length = (uint32_t)length;
        }

        // Written whole, straight into the text: measured first, its room asked, and bounded as a
        // character is - before, a buffer of 1024 bytes cut a long name's line and handed the cut text out ok.
        void _output_format(compiler_t *compiler, const char *format, ...)
        {
            if (_output_stopped(compiler))
            {
                return;
            }
            va_list arguments;
            va_start(arguments, format);
            va_list measure;
            va_copy(measure, arguments);
            int measured = vsnprintf(nullptr, 0, format, measure);
            va_end(measure);
            if (measured > 0)
            {
                uint64_t length = (uint64_t)compiler->output.length + (uint64_t)measured;
                if (length > MAXIMUM_COMPILED_TEXT_BYTES)
                {
                    _output_too_large(compiler);
                }
                else if (!list_reserve(&compiler->output, (uint32_t)length + 1)) // the formatter's own terminator, not counted
                {
                    _compiled_not_held(compiler);
                }
                else
                {
                    vsnprintf(compiler->output.data + compiler->output.length, (size_t)measured + 1, format, arguments);
                    compiler->output.length = (uint32_t)length;
                }
            }
            va_end(arguments);
        }

        void _output_indent(compiler_t *compiler)
        {
            for (uint32_t level = 0; level < compiler->indent; level++)
            {
                _output(compiler, "    ");
            }
        }

        // ---- reflection ------------------------------------------------------------

        static value_type_t _value_type(type_t type)
        {
            value_type_t value = {};
            value.rows = type.rows;
            value.columns = type.columns;
            value.array_count = type.array_count;
            value.scalar = type.kind == type_kind_t::structure ? scalar_t::structure : type.scalar;
            return value;
        }

        // **A result is made whole or not handed out**: every room of it - each string, each array, each
        // flattened member - is asked of `allocator` (the result's own arena, or what a sweep hands in over it). The first
        // refusal marks the maker, every later ask answers nothing, and the entry is then a failed result that says so.
        // Before, the rooms were written through unasked, and a name past 511 bytes was cut.
        struct _result_maker_t
        {
            result_t *result;
            allocator_t *allocator;
            bool refused;
            uint64_t member_name_bytes; // the flattened member names made so far, their terminators included
            bool names_past_bound;      // ... past MAXIMUM_REFLECTION_NAME_BYTES: refused, and said by its own words
        };

        static char *_result_bytes(_result_maker_t *maker, size_t size)
        {
            char *memory = maker->refused ? nullptr : (char *)allocate(maker->allocator, size, 1);
            maker->refused = maker->refused || !memory;
            return memory;
        }

        template <typename T>
        static T *_result_array(_result_maker_t *maker, size_t count)
        {
            T *array = maker->refused ? nullptr : allocate_array<T>(maker->allocator, count);
            maker->refused = maker->refused || !array;
            return array;
        }

        // A copy ending in its own terminator, the sum made in size_t; "" when refused (the result is not handed out).
        static const char *_result_string(_result_maker_t *maker, string_t text)
        {
            char *copy = _result_bytes(maker, (size_t)text.length + 1);
            if (!copy)
            {
                return "";
            }
            if (text.length)
            {
                memcpy(copy, text.data, text.length);
            }
            copy[text.length] = 0;
            return copy;
        }

        // Written whole, whatever its length: measured, its room asked, then written.
        static const char *_result_format(_result_maker_t *maker, const char *format, ...)
        {
            va_list arguments;
            va_start(arguments, format);
            va_list measure;
            va_copy(measure, arguments);
            int measured = vsnprintf(nullptr, 0, format, measure);
            va_end(measure);
            maker->refused = maker->refused || measured < 0; // a text that cannot be formatted is not made: never "" in a result handed out ok
            char *copy = measured >= 0 ? _result_bytes(maker, (size_t)measured + 1) : nullptr;
            if (copy)
            {
                vsnprintf(copy, (size_t)measured + 1, format, arguments);
            }
            va_end(arguments);
            return copy ? copy : "";
        }

        // A flattened name's room counted before it is asked: `length` bytes and a terminator, summed in 64
        // bits over the result. Past MAXIMUM_REFLECTION_NAME_BYTES the maker is refused - nothing more is made - and the
        // entry says the bound's words (_compile_entry).
        static bool _member_name_counted(_result_maker_t *maker, uint64_t length)
        {
            maker->member_name_bytes += length + 1;
            if (maker->member_name_bytes > MAXIMUM_REFLECTION_NAME_BYTES)
            {
                maker->names_past_bound = true;
                maker->refused = true;
            }
            return !maker->refused;
        }

        // `prefix` is `prefix_length` bytes: the enclosing members' names, each followed by a dot.
        static void _flatten_members(_result_maker_t *maker, struct_declaration_t *structure, uint32_t base_offset, const char *prefix, uint64_t prefix_length, list_t<uniform_member_t> *members)
        {
            for (uint32_t member_index = 0; member_index < structure->members.length && !maker->refused; member_index++)
            {
                member_t &member = structure->members.data[member_index];
                if (member.type.kind == type_kind_t::structure && member.type.array_count == 0)
                {
                    uint64_t nested_length = prefix_length + member.name.length + 1;
                    if (!_member_name_counted(maker, nested_length))
                    {
                        return;
                    }
                    const char *nested_prefix = _result_format(maker, "%s%.*s.", prefix, (int)member.name.length, member.name.data);
                    _flatten_members(maker, member.type.structure, base_offset + member.offset, nested_prefix, nested_length, members);
                    continue;
                }
                if (!_member_name_counted(maker, prefix_length + member.name.length))
                {
                    return;
                }
                uniform_member_t reflected = {};
                reflected.name = _result_format(maker, "%s%.*s", prefix, (int)member.name.length, member.name.data);
                reflected.type = _value_type(member.type);
                reflected.offset = base_offset + member.offset;
                reflected.size = member.size;
                reflected.array_stride = member.type.array_count ? member.size / member.type.array_count : 0;
                if (!list_push(members, reflected))
                {
                    maker->refused = true; // a member left out of the reflection is a binding the app never finds
                }
            }
        }

        // The flattened members of `structure`, kept in the result.
        static uniform_member_t *_result_members(_result_maker_t *maker, compiler_t *compiler, struct_declaration_t *structure, uint32_t *count)
        {
            list_t<uniform_member_t> members = {};
            list_init(&members, compiler->allocator, structure->members.length);
            _flatten_members(maker, structure, 0, "", 0, &members);
            uniform_member_t *kept = _result_array<uniform_member_t>(maker, (size_t)members.length + 1);
            *count = kept ? members.length : 0;
            if (kept && members.length)
            {
                memcpy(kept, members.data, members.length * sizeof(uniform_member_t));
            }
            return kept;
        }

        // Every array is had before anything is written into it, and nothing more is made once a room was refused: the
        // entry is then refused whole (_compile_entry), so a partial reflection is never read.
        static void _build_reflection(compiler_t *compiler, _result_maker_t *maker)
        {
            reflection_t &reflection = maker->result->reflection;
            reflection.stage = compiler->stage;
            function_t *entry = compiler->entry;

            reflection.uniform_blocks = _result_array<uniform_block_t>(maker, (size_t)entry->used_blocks.length + 1);
            for (uint32_t block_index = 0; block_index < entry->used_blocks.length && !maker->refused; block_index++)
            {
                shaders::uniform_declaration_t *block = entry->used_blocks.data[block_index];
                uniform_block_t &reflected = reflection.uniform_blocks[block_index];
                reflected.name = _result_string(maker, block->name);
                reflected.slot = block->slot;
                reflected.size = block->structure->uniform_size;
                reflected.members = _result_members(maker, compiler, block->structure, &reflected.member_count);
                reflection.uniform_block_count = block_index + 1;
            }

            uint32_t texture_count = 0;
            uint32_t sampler_count = 0;
            for (uint32_t resource_index = 0; resource_index < entry->used_resources.length; resource_index++)
            {
                if (entry->used_resources.data[resource_index]->kind == resource_kind_t::texture2d)
                {
                    texture_count++;
                }
                else
                {
                    sampler_count++;
                }
            }
            reflection.textures = _result_array<sampled_texture_t>(maker, (size_t)texture_count + 1);
            reflection.samplers = _result_array<resource_t>(maker, (size_t)sampler_count + 1);
            reflection.storage_buffers = _result_array<storage_buffer_t>(maker, (size_t)entry->used_resources.length + 1);
            reflection.storage_textures = _result_array<storage_texture_t>(maker, (size_t)entry->used_resources.length + 1);
            for (uint32_t resource_index = 0; resource_index < entry->used_resources.length && !maker->refused; resource_index++)
            {
                resource_declaration_t *resource = entry->used_resources.data[resource_index];
                const char *name = _result_string(maker, resource->name);
                switch (resource->kind)
                {
                case resource_kind_t::texture2d:
                    reflection.textures[reflection.texture_count++] = {name, resource->slot, _value_type(_storage_element_type(resource->type))};
                    break;
                case resource_kind_t::sampler:
                    reflection.samplers[reflection.sampler_count++] = {name, resource->slot};
                    break;
                case resource_kind_t::storage_texture:
                {
                    storage_texture_t reflected = {name, resource->slot, resource->type.readwrite, _value_type(_storage_element_type(resource->type))};
                    reflection.storage_textures[reflection.storage_texture_count++] = reflected;
                    break;
                }
                case resource_kind_t::storage_buffer:
                {
                    type_t element = _storage_element_type(resource->type);
                    storage_buffer_t reflected = {};
                    reflected.name = name;
                    reflected.slot = resource->slot;
                    reflected.readwrite = resource->type.readwrite;
                    reflected.element = _value_type(element);
                    _storage_element_layout(compiler, element, resource->location, &reflected.element_size);
                    if (element.kind == type_kind_t::structure)
                    {
                        reflected.members = _result_members(maker, compiler, element.structure, &reflected.member_count);
                    }
                    reflection.storage_buffers[reflection.storage_buffer_count++] = reflected;
                    break;
                }
                }
            }
            reflection.sampler_slot_count = compiler->sampler_slot_count;
            reflection.storage_texture_slot_count = compiler->readonly_storage_texture_slot_count;
            reflection.storage_buffer_slot_count = compiler->readonly_storage_buffer_slot_count;
            reflection.readwrite_storage_texture_slot_count = compiler->readwrite_storage_texture_slot_count;
            reflection.readwrite_storage_buffer_slot_count = compiler->readwrite_storage_buffer_slot_count;
            reflection.uniform_buffer_slot_count = compiler->uniform_slot_count;
            if (compiler->stage == stage_t::compute)
            {
                reflection.threadgroup_size[0] = entry->threadgroup_size[0];
                reflection.threadgroup_size[1] = entry->threadgroup_size[1];
                reflection.threadgroup_size[2] = entry->threadgroup_size[2];
            }

            struct_declaration_t *input = entry->parameters.length ? entry->parameters.data[0].type.structure : nullptr;
            if (compiler->stage == stage_t::vertex && input && !maker->refused)
            {
                reflection.inputs = _result_array<stage_input_t>(maker, (size_t)input->members.length + 1);
                for (uint32_t member_index = 0; member_index < input->members.length && !maker->refused; member_index++)
                {
                    member_t &member = input->members.data[member_index];
                    if (member.annotation == annotation_t::record_index)
                    {
                        reflection.record_index = true; // pyco base's attribute, not one of the app's inputs
                    }
                    if (member.annotation != annotation_t::location)
                    {
                        continue;
                    }
                    stage_input_t reflected = {_result_string(maker, member.name), member.annotation_index, _value_type(member.type)};
                    reflection.inputs[reflection.input_count++] = reflected;
                }
            }
            if (compiler->stage == stage_t::fragment && !maker->refused)
            {
                type_t output = entry->return_type;
                if (output.kind == type_kind_t::structure)
                {
                    reflection.outputs = _result_array<stage_output_t>(maker, (size_t)output.structure->members.length + 1);
                    for (uint32_t member_index = 0; member_index < output.structure->members.length && !maker->refused; member_index++)
                    {
                        member_t &member = output.structure->members.data[member_index];
                        stage_output_t reflected = {_result_string(maker, member.name), member.annotation_index, _value_type(member.type)};
                        reflection.outputs[reflection.output_count++] = reflected;
                    }
                }
                else if (output.kind != type_kind_t::void_type)
                {
                    reflection.outputs = _result_array<stage_output_t>(maker, 1);
                    if (reflection.outputs)
                    {
                        stage_output_t reflected = {"", entry->annotation_index, _value_type(output)};
                        reflection.outputs[reflection.output_count++] = reflected;
                    }
                }
            }
        }

        // ---- compile ---------------------------------------------------------------
        // A module (preprocess, lex, parse, check declarations and bodies) is compiled once;
        // every entry point then only needs its own check (reachability, slots, stage rules)
        // and emit. compile() does one entry, compile_program() every entry of a file.

        static const char *_default_entry_point(stage_t stage)
        {
            return stage == stage_t::vertex ? "vertex_main" : stage == stage_t::fragment ? "fragment_main"
                                                                                         : "compute_main";
        }

        static void _compiler_init(compiler_t *compiler, allocator_t *backing, const char *name, target_t target)
        {
            *compiler = {};
            arena_init(&compiler->arena, backing, 256 * 1024);
            compiler->arena_allocator = arena_allocator(&compiler->arena);
            compiler->allocator = &compiler->arena_allocator;
            compiler->name = name ? name : "<source>";
            compiler->target = target;
            list_init(&compiler->messages, compiler->allocator, 256);
        }

        static bool _compile_module(compiler_t *compiler, const char *source, const define_t *defines, uint32_t define_count)
        {
            bool ok = source != nullptr;
            if (!ok)
            {
                location_t location = {0, 0};
                _error(compiler, location, "no source");
            }
            ok = ok && _preprocess(compiler, source, defines, define_count);
            ok = ok && _lex(compiler);
            ok = ok && _parse(compiler);
            ok = ok && _check_module(compiler);
            return ok && !compiler->not_held; // a refusal said once fails the module, whichever phase met it
        }

        static void _result_init(result_t *result, allocator_t *backing)
        {
            *result = {};
            arena_init(&result->_arena, backing, 64 * 1024);
            result->messages = "";
        }

        // The words a result says when even its messages could not be held: a literal, as a program's are.
        static const char *const RESULT_NOT_HELD = "the compiled shader could not be held\n";

        // Where the compiler's messages stood: what was written, and how many lines it could not hold.
        struct _messages_mark_t
        {
            uint32_t length;
            uint32_t dropped;
            uint32_t past_bound;
        };

        static _messages_mark_t _messages_mark(const compiler_t *compiler) { return {compiler->messages.length, compiler->messages_dropped, compiler->messages_past_bound}; }

        // The lines not kept, said: a room refused and the bound reached each in its own words. Two lines at the most.
        static void _count_lines(uint32_t dropped, uint32_t past_bound, char *text, size_t capacity)
        {
            int written = 0;
            text[0] = 0;
            if (dropped)
            {
                written = snprintf(text, capacity, "%u message(s) could not be held\n", dropped);
            }
            if (past_bound && written >= 0 && (size_t)written < capacity)
            {
                snprintf(text + written, capacity - (size_t)written, "%u message(s) past the messages' bound of %u bytes were not kept\n", past_bound, MAXIMUM_SHADER_MESSAGES_BYTES);
            }
        }

        // The messages since `mark`, kept in the result - and the lines that could not be held, said in one line more:
        // before, a refused line was left to the count alone, and the messages came back a line short
        // with no word of it.
        static const char *_result_messages(_result_maker_t *maker, const compiler_t *compiler, _messages_mark_t mark)
        {
            string_t messages = {compiler->messages.data + mark.length, compiler->messages.length - mark.length};
            uint32_t dropped = compiler->messages_dropped - mark.dropped;
            uint32_t past_bound = compiler->messages_past_bound - mark.past_bound;
            if (!dropped && !past_bound)
            {
                return messages.length ? _result_string(maker, messages) : "";
            }
            char counts[256];
            _count_lines(dropped, past_bound, counts, sizeof(counts));
            return _result_format(maker, "%.*s%s", (int)messages.length, messages.data, counts); // an int by MAXIMUM_SHADER_MESSAGES_BYTES's static_assert
        }

        // One entry point of a checked module. `result` gets its own arena over `backing`
        // and the diagnostics this entry added.
        static void _entry_messages(compiler_t *compiler, _result_maker_t *maker, _messages_mark_t mark)
        {
            maker->result->entry_point_missing = compiler->entry_point_missing;
            if (compiler->messages.length > mark.length || compiler->messages_dropped > mark.dropped || compiler->messages_past_bound > mark.past_bound)
            {
                maker->result->messages = _result_messages(maker, compiler, mark);
            }
        }

        // A result that could not be held whole, or whose text could not: a failed one, made afresh, that
        // holds this entry's messages - the refusal's among them - or, when even those cannot be held, the refusal's words.
        static void _result_failed(compiler_t *compiler, result_t *result, allocator_t *backing, allocator_t *allocator, _messages_mark_t message_mark, bool say)
        {
            arena_free(&result->_arena);
            _result_init(result, backing);
            if (say)
            {
                location_t location = compiler->entry ? compiler->entry->location : location_t{1, 1};
                _error(compiler, location, "the compiled shader could not be held");
            }
            allocator_t own = arena_allocator(&result->_arena);
            _result_maker_t maker = {result, allocator ? allocator : &own, false};
            _entry_messages(compiler, &maker, message_mark);
            if (maker.refused)
            {
                result->messages = RESULT_NOT_HELD;
            }
        }

        // `allocator`: what the result's rooms are asked of - null, the result's own arena; a sweep hands in one over it.
        void _compile_entry(compiler_t *compiler, stage_t stage, const char *entry_point, allocator_t *backing, result_t *result, allocator_t *allocator)
        {
            _result_init(result, backing);
            allocator_t own = arena_allocator(&result->_arena);
            _result_maker_t maker = {result, allocator ? allocator : &own, false};
            compiler->stage = stage;
            compiler->entry_point_name = string(entry_point ? entry_point : _default_entry_point(stage));
            compiler->error_count = 0; // the module checked clean; errors from an earlier entry (a probed name that does not exist) are that entry's
            _messages_mark_t message_mark = _messages_mark(compiler);
            string_t text = {};                                                                      // the emitter's own answer of how long it is
            bool ok = _check_entry_point(compiler) && !compiler->not_held && _emit(compiler, &text); // nothing is emitted from a check not held
            if (!ok)
            {
                _entry_messages(compiler, &maker, message_mark);
                if (maker.refused)
                {
                    _result_failed(compiler, result, backing, allocator, message_mark, false); // the messages alone, then the words
                }
                return;
            }
            result->text = _result_string(&maker, text);
            result->text_length = text.length;
            result->entry_point = _result_string(&maker, compiler->entry_point_name);
            _build_reflection(compiler, &maker);
            if (maker.names_past_bound)
            {
                // The flattened member names past their bound: the entry is refused in the bound's words,
                // and its result is a failed one holding the messages, as a refusal's is.
                location_t location = compiler->entry ? compiler->entry->location : location_t{1, 1};
                _error(compiler, location, "the reflection's member names grow past %u bytes", MAXIMUM_REFLECTION_NAME_BYTES);
                _result_failed(compiler, result, backing, allocator, message_mark, false);
                return;
            }
            list_t<char> cpp = {};
            list_init(&cpp, compiler->allocator, 1024);
            _emit_cpp_uniforms(compiler, &cpp);
            if (_output_stopped(compiler))
            {
                // The C++ declarations are compiled text too: past the bound, or their room refused,
                // the entry is refused, and its result is a failed one that holds the messages
                // alone, the bound's or the refusal's among them - said by the writer that stopped.
                _result_failed(compiler, result, backing, allocator, message_mark, false);
                return;
            }
            string_t cpp_text = {cpp.data, cpp.length};
            result->cpp_uniforms = _result_string(&maker, cpp_text);
            _entry_messages(compiler, &maker, message_mark);
            if (maker.refused)
            {
                _result_failed(compiler, result, backing, allocator, message_mark, true); // said here: no writer of the text met it
                return;
            }
            result->ok = true;
        }

        result_t compile(const compile_description_t &description)
        {
            allocator_t *backing = description.allocator ? description.allocator : allocator_default();
            compiler_t compiler;
            _compiler_init(&compiler, backing, description.name, description.target);
            result_t result;
            if (_compile_module(&compiler, description.source, description.defines, description.define_count))
            {
                _compile_entry(&compiler, description.stage, description.entry_point, backing, &result, nullptr);
            }
            else
            {
                _result_init(&result, backing);
                allocator_t own = arena_allocator(&result._arena);
                _result_maker_t maker = {&result, &own, false};
                result.messages = _result_messages(&maker, &compiler, {});
                if (maker.refused)
                {
                    result.messages = RESULT_NOT_HELD; // never a copy written through a refused room
                }
            }
            arena_free(&compiler.arena);
            return result;
        }

        void free(result_t *result)
        {
            if (!result)
            {
                return;
            }
            arena_free(&result->_arena);
            *result = {};
        }

        // ---- programs ------------------------------------------------------------------

        bool device_target(graphics::context_t graphics, target_t *target)
        {
            uint32_t formats = graphics::shader_formats(graphics);
            if (formats & graphics::SHADER_FORMAT_MSL)
            {
                *target = target_t::msl;
            }
            else if (formats & graphics::SHADER_FORMAT_DXBC)
            {
                *target = target_t::hlsl;
            }
            else
            {
                set_error("shaders::device_target: the device takes neither MSL nor HLSL/DXBC (supported formats 0x%x); SPIR-V output is not available yet", formats);
                return false;
            }
            return true;
        }

        // **A program's and a set's messages are made whole or not handed out**: every push is asked, and
        // so is the terminator - unasked, a refused one left `messages` a C string with no end, read past its block. Once
        // a push is refused nothing more is made, and the text handed out is the refusal's own words, a literal.
        struct _messages_t
        {
            list_t<char> list;
            bool refused;
        };

        static void _messages_append(_messages_t *messages, const char *text, uint32_t length)
        {
            for (uint32_t character_index = 0; character_index < length && !messages->refused; character_index++)
            {
                messages->refused = !list_push(&messages->list, text[character_index]);
            }
        }

        static void _messages_append(_messages_t *messages, const char *text) { _messages_append(messages, text, (uint32_t)strlen(text)); }

        // The messages as a C string: "" when there are none, `refused_words` when they could not be held.
        static const char *_messages_text(_messages_t *messages, const char *refused_words)
        {
            if (!messages->refused && messages->list.length)
            {
                messages->refused = !list_push(&messages->list, '\0');
            }
            if (messages->refused)
            {
                return refused_words;
            }
            return messages->list.length ? messages->list.data : "";
        }

        program_t compile_program(target_t target, const program_description_t &description)
        {
            static const char *const NOT_HELD = "compile_program: the program could not be held\n";
            program_t program = {};
            allocator_t *backing = description.allocator ? description.allocator : allocator_default();
            arena_init(&program._arena, backing, 4 * 1024);
            allocator_t program_allocator = arena_allocator(&program._arena);
            program.target = target;
            program.messages = "";
            program.label = string_duplicate(&program_allocator, description.label ? description.label : (description.name ? description.name : "program"));
            if (!program.label)
            {
                program.label = "program";
                program.messages = NOT_HELD;
                return program; // refused before anything was compiled: the program is a failed one, said by its words
            }
            _messages_t messages = {};
            list_init(&messages.list, &program_allocator, 256);

            compiler_t compiler;
            _compiler_init(&compiler, backing, description.name, target);
            compiler.symbols = description.symbols;
            if (compiler.symbols)
            {
                list_init(&compiler.uses, compiler.allocator, 512);
                list_init(&compiler.variables, compiler.allocator, 64);
            }
            bool ok = _compile_module(&compiler, description.source, description.defines, description.define_count);
            _messages_append(&messages, compiler.messages.data, compiler.messages.length);
            if (compiler.messages_dropped || compiler.messages_past_bound)
            {
                char counts[256];
                _count_lines(compiler.messages_dropped, compiler.messages_past_bound, counts, sizeof(counts));
                _messages_append(&messages, counts); // the module's own; each entry's are in its result's messages
            }
            if (ok)
            {
                static const entry_point_t DEFAULTS[3] = {{stage_t::vertex, "vertex_main", true}, {stage_t::fragment, "fragment_main", true}, {stage_t::compute, "compute_main", true}};
                bool probing = description.entry_point_count == 0; // the defaults: whichever exist
                const entry_point_t *requests = probing ? DEFAULTS : description.entry_points;
                uint32_t request_count = probing ? 3 : description.entry_point_count;
                program.entries = allocate_array<result_t>(&program_allocator, request_count);
                if (!program.entries)
                {
                    ok = false;
                    messages.refused = true; // nowhere to keep an entry's result: the program is not held
                    request_count = 0;
                }
                for (uint32_t request_index = 0; request_index < request_count; request_index++)
                {
                    const entry_point_t *request = &requests[request_index];
                    result_t result;
                    _compile_entry(&compiler, request->stage, request->name, backing, &result, nullptr);
                    if (result.ok)
                    {
                        program.entries[program.entry_count++] = result;
                    }
                    else if (result.entry_point_missing && request->optional)
                    {
                        free(&result); // not in the file and nobody insisted
                    }
                    else
                    {
                        ok = false;
                        _messages_append(&messages, result.messages);
                        free(&result);
                    }
                }
                if (ok && !program.entry_count)
                {
                    ok = false;
                    _messages_append(&messages, "no entry point found: the file has none of vertex_main, fragment_main, compute_main\n");
                }
            }
            // Before the compiler's arena goes: the table is published into the program's, and
            // it is published whether or not the compile succeeded - an editor's hover must not
            // go dark for the seconds a file is half-typed, and what was resolved is still true.
            bool symbols_held = true;
            program.symbols = _build_symbols(&compiler, &program._arena, &symbols_held);
            if (!symbols_held)
            {
                // Asked for its symbols and not able to hold them whole: not handed out as compiled. Only
                // a compile that asks for symbols makes these asks.
                ok = false;
                _messages_append(&messages, RESULT_NOT_HELD);
            }
            arena_free(&compiler.arena);
            program.messages = _messages_text(&messages, NOT_HELD);
            ok = ok && !messages.refused; // a program whose messages could not be held is not handed out as compiled
            program.ok = ok;
            return program;
        }

        void free(program_t *program)
        {
            if (!program)
            {
                return;
            }
            for (uint32_t entry_index = 0; entry_index < program->entry_count; entry_index++)
            {
                free(&program->entries[entry_index]);
            }
            arena_free(&program->_arena);
            *program = {};
        }

        const result_t *find_entry(const program_t &program, stage_t stage, const char *name)
        {
            for (uint32_t entry_index = 0; entry_index < program.entry_count; entry_index++)
            {
                const result_t *entry = &program.entries[entry_index];
                if (entry->reflection.stage == stage && (!name || strcmp(entry->entry_point, name) == 0))
                {
                    return entry;
                }
            }
            return nullptr;
        }

        static void _fill_stage(target_t target, const result_t *result, graphics::shader_stage_description_t *stage)
        {
            graphics::shader_code_t code = {result->text, result->text_length};
            if (target == target_t::msl)
            {
                stage->msl = code;
            }
            else
            {
                stage->hlsl = code;
            }
            stage->entry_point = result->entry_point;
            stage->sampler_count = result->reflection.sampler_slot_count;
            stage->storage_texture_count = result->reflection.storage_texture_slot_count;
            stage->storage_buffer_count = result->reflection.storage_buffer_slot_count;
            stage->uniform_buffer_count = result->reflection.uniform_buffer_slot_count;
            stage->record_index = result->reflection.record_index;
        }

        static const char *_program_label(const program_t &program)
        {
            return program.label ? program.label : "?";
        }

        graphics::shader_description_t shader_description(const program_t &program, const char *vertex_entry_point, const char *fragment_entry_point)
        {
            graphics::shader_description_t shader = {};
            if (!program.ok)
            {
                set_error("shaders::shader_description(%s): the program did not compile:\n%s", _program_label(program), program.messages);
                return {};
            }
            const result_t *vertex = find_entry(program, stage_t::vertex, vertex_entry_point);
            const result_t *fragment = find_entry(program, stage_t::fragment, fragment_entry_point);
            if (!vertex || !fragment)
            {
                const char *wanted = !vertex ? vertex_entry_point : fragment_entry_point;
                set_error("shaders::shader_description(%s): the program has no %s entry point%s%s", _program_label(program), !vertex ? "vertex" : "fragment", wanted ? " named " : "", wanted ? wanted : "");
                return {};
            }
            shader.label = program.label;
            _fill_stage(program.target, vertex, &shader.vertex);
            _fill_stage(program.target, fragment, &shader.fragment);
            return shader;
        }

        graphics::compute_pipeline_description_t compute_pipeline_description(const program_t &program, const char *entry_point)
        {
            graphics::compute_pipeline_description_t pipeline = {};
            if (!program.ok)
            {
                set_error("shaders::compute_pipeline_description(%s): the program did not compile:\n%s", _program_label(program), program.messages);
                return {};
            }
            const result_t *result = find_entry(program, stage_t::compute, entry_point);
            if (!result)
            {
                set_error("shaders::compute_pipeline_description(%s): the program has no compute entry point%s%s", _program_label(program), entry_point ? " named " : "", entry_point ? entry_point : "");
                return {};
            }
            graphics::shader_code_t code = {result->text, result->text_length};
            if (program.target == target_t::msl)
            {
                pipeline.msl = code;
            }
            else
            {
                pipeline.hlsl = code;
            }
            pipeline.entry_point = result->entry_point;
            pipeline.sampler_count = result->reflection.sampler_slot_count;
            pipeline.readonly_storage_texture_count = result->reflection.storage_texture_slot_count;
            pipeline.readonly_storage_buffer_count = result->reflection.storage_buffer_slot_count;
            pipeline.readwrite_storage_texture_count = result->reflection.readwrite_storage_texture_slot_count;
            pipeline.readwrite_storage_buffer_count = result->reflection.readwrite_storage_buffer_slot_count;
            pipeline.uniform_buffer_count = result->reflection.uniform_buffer_slot_count;
            pipeline.threadgroup_size[0] = result->reflection.threadgroup_size[0];
            pipeline.threadgroup_size[1] = result->reflection.threadgroup_size[1];
            pipeline.threadgroup_size[2] = result->reflection.threadgroup_size[2];
            pipeline.label = program.label;
            return pipeline;
        }

        graphics::shader_t make_shader(graphics::context_t graphics, const program_t &program, const char *vertex_entry_point, const char *fragment_entry_point)
        {
            graphics::shader_description_t description = shader_description(program, vertex_entry_point, fragment_entry_point);
            if (!description.vertex.entry_point)
            {
                return {};
            }
            return graphics::make_shader(graphics, description);
        }

        graphics::compute_pipeline_t make_compute_pipeline(graphics::context_t graphics, const program_t &program, const char *entry_point)
        {
            graphics::compute_pipeline_description_t description = compute_pipeline_description(program, entry_point);
            if (!description.entry_point)
            {
                return {};
            }
            return graphics::make_compute_pipeline(graphics, description);
        }

        bool reload(graphics::context_t graphics, graphics::shader_t shader, const program_t &program, const char *vertex_entry_point, const char *fragment_entry_point)
        {
            graphics::shader_description_t description = shader_description(program, vertex_entry_point, fragment_entry_point);
            if (!description.vertex.entry_point)
            {
                return false;
            }
            return graphics::reload(graphics, shader, description);
        }

        bool reload(graphics::context_t graphics, graphics::compute_pipeline_t pipeline, const program_t &program, const char *entry_point)
        {
            graphics::compute_pipeline_description_t description = compute_pipeline_description(program, entry_point);
            if (!description.entry_point)
            {
                return false;
            }
            return graphics::reload(graphics, pipeline, description);
        }

        graphics::shader_t make_shader(graphics::context_t graphics, const program_description_t &description, const char *vertex_entry_point, const char *fragment_entry_point)
        {
            target_t target = target_t::msl;
            if (!device_target(graphics, &target))
            {
                return {};
            }
            program_description_t wanted = description;
            entry_point_t entry_points[2] = {{stage_t::vertex, vertex_entry_point ? vertex_entry_point : "vertex_main"}, {stage_t::fragment, fragment_entry_point ? fragment_entry_point : "fragment_main"}};
            if (!wanted.entry_point_count)
            {
                wanted.entry_points = entry_points;
                wanted.entry_point_count = 2;
            }
            wanted.allocator = allocator_temporary();
            program_t program = compile_program(target, wanted);
            graphics::shader_t shader = {};
            if (program.ok)
            {
                shader = make_shader(graphics, program, vertex_entry_point, fragment_entry_point);
            }
            else
            {
                set_error("shaders::make_shader(%s): compilation failed:\n%s", program.label, program.messages);
            }
            free(&program);
            return shader;
        }

        graphics::compute_pipeline_t make_compute_pipeline(graphics::context_t graphics, const program_description_t &description, const char *entry_point)
        {
            target_t target = target_t::msl;
            if (!device_target(graphics, &target))
            {
                return {};
            }
            program_description_t wanted = description;
            entry_point_t entry_points[1] = {{stage_t::compute, entry_point ? entry_point : "compute_main"}};
            if (!wanted.entry_point_count)
            {
                wanted.entry_points = entry_points;
                wanted.entry_point_count = 1;
            }
            wanted.allocator = allocator_temporary();
            program_t program = compile_program(target, wanted);
            graphics::compute_pipeline_t pipeline = {};
            if (program.ok)
            {
                pipeline = make_compute_pipeline(graphics, program, entry_point);
            }
            else
            {
                set_error("shaders::make_compute_pipeline(%s): compilation failed:\n%s", program.label, program.messages);
            }
            free(&program);
            return pipeline;
        }

        // ---- variants --------------------------------------------------------------------

        static uint32_t _feature_radix(const feature_t &feature)
        {
            return feature.value_count ? feature.value_count : 2;
        }

        // **The product in 64 bits, held to MAXIMUM_VARIANTS**: in 32 bits six features of 64 wrapped to
        // 0, and compile_variants answered ok with no program while variant() read past the array. Past the bound no set
        // holds the features: 0. A product at or under the bound is at most 4,096, so it times any radix stays in 64 bits.
        uint32_t variant_count(const feature_t *features, uint32_t feature_count)
        {
            uint64_t count = 1;
            for (uint32_t feature_index = 0; feature_index < feature_count; feature_index++)
            {
                count *= _feature_radix(features[feature_index]);
                if (count > MAXIMUM_VARIANTS)
                {
                    return 0;
                }
            }
            return (uint32_t)count;
        }

        // Under variant_count's bound the index and its strides are at most MAXIMUM_VARIANTS; past it no set holds the
        // features, and the index is 0.
        uint32_t variant_index(const feature_t *features, uint32_t feature_count, const uint32_t *values)
        {
            if (!variant_count(features, feature_count))
            {
                return 0;
            }
            uint32_t index = 0;
            uint32_t stride = 1;
            for (uint32_t feature_index = 0; feature_index < feature_count; feature_index++)
            {
                uint32_t radix = _feature_radix(features[feature_index]);
                PYCO_ASSERT(values[feature_index] < radix);
                index += (values[feature_index] < radix ? values[feature_index] : radix - 1) * stride;
                stride *= radix;
            }
            return index;
        }

        void variant_values(const feature_t *features, uint32_t feature_count, uint32_t index, uint32_t *values)
        {
            for (uint32_t feature_index = 0; feature_index < feature_count; feature_index++)
            {
                uint32_t radix = _feature_radix(features[feature_index]);
                values[feature_index] = index % radix;
                index /= radix;
            }
        }

        static const char *_value_text(uint32_t value)
        {
            static const char *TEXT[MAXIMUM_FEATURE_VALUES] = {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", "13", "14", "15", "16", "17", "18", "19", "20", "21", "22", "23", "24", "25", "26", "27", "28", "29", "30", "31", "32", "33", "34", "35", "36", "37", "38", "39", "40", "41", "42", "43", "44", "45", "46", "47", "48", "49", "50", "51", "52", "53", "54", "55", "56", "57", "58", "59", "60", "61", "62", "63"};
            static_assert(MAXIMUM_FEATURE_VALUES == 64, "extend the value table");
            return TEXT[value < MAXIMUM_FEATURE_VALUES ? value : MAXIMUM_FEATURE_VALUES - 1];
        }

        uint32_t variant_defines(const feature_t *features, uint32_t feature_count, uint32_t index, define_t *defines)
        {
            uint32_t values[MAXIMUM_FEATURES];
            variant_values(features, feature_count, index, values);
            uint32_t count = 0;
            for (uint32_t feature_index = 0; feature_index < feature_count; feature_index++)
            {
                const feature_t &feature = features[feature_index];
                if (!feature.value_count && !values[feature_index])
                {
                    continue; // an off boolean is undefined, so `#if FEATURE` and `#ifdef FEATURE` both work
                }
                defines[count].name = feature.name;
                defines[count].value = _value_text(values[feature_index]);
                count++;
            }
            return count;
        }

        struct _variant_batch_t
        {
            const variant_set_description_t *description;
            variant_set_t *set;
            target_t target;
            const define_t *defines; // variant_count x defines_per_variant
            const uint32_t *define_counts;
            const char *const *labels;
            const bool *included;
            uint32_t defines_per_variant;
        };

        static void _compile_variant_range(void *user_data, uint32_t begin, uint32_t end, uint32_t)
        {
            _variant_batch_t *batch = (_variant_batch_t *)user_data;
            for (uint32_t index = begin; index < end; index++)
            {
                if (!batch->included[index])
                {
                    continue;
                }
                program_description_t description = batch->description->program;
                description.defines = batch->defines + (size_t)index * batch->defines_per_variant;
                description.define_count = batch->define_counts[index];
                description.label = batch->labels[index];
                batch->set->programs[index] = compile_program(batch->target, description); // distinct elements: no two jobs write the same one
            }
        }

        variant_set_t compile_variants(target_t target, const variant_set_description_t &description, jobs::context_t jobs)
        {
            variant_set_t set = {};
            allocator_t *backing = description.program.allocator ? description.program.allocator : allocator_default();
            arena_init(&set._arena, backing, 16 * 1024);
            allocator_t set_allocator = arena_allocator(&set._arena);
            // **Every allocation of the set is asked**: refused, the set is a failed one said by these
            // words, its count and its programs left zero - nothing is compiled, and free() and variant() find nothing.
            static const char *const NOT_HELD = "compile_variants: the variant set could not be held\n";
            set.messages = "";
            if (description.feature_count > MAXIMUM_FEATURES)
            {
                const char *words = string_format(&set_allocator, "compile_variants: %u features, MAXIMUM_FEATURES is %u\n", description.feature_count, MAXIMUM_FEATURES);
                set.messages = words ? words : NOT_HELD;
                return set;
            }
            set.feature_count = description.feature_count;
            for (uint32_t feature_index = 0; feature_index < description.feature_count; feature_index++)
            {
                set.features[feature_index] = description.features[feature_index];
                set.features[feature_index].name = string_duplicate(&set_allocator, description.features[feature_index].name);
                if (!set.features[feature_index].name)
                {
                    set.messages = NOT_HELD;
                    return set;
                }
                if (set.features[feature_index].value_count > MAXIMUM_FEATURE_VALUES)
                {
                    const char *words = string_format(&set_allocator, "compile_variants: feature '%s' has %u values, MAXIMUM_FEATURE_VALUES is %u\n", set.features[feature_index].name, set.features[feature_index].value_count,
                                                      MAXIMUM_FEATURE_VALUES);
                    set.messages = words ? words : NOT_HELD;
                    return set;
                }
            }
            uint32_t count = variant_count(set.features, set.feature_count);
            if (!count)
            {
                const char *words = string_format(&set_allocator, "compile_variants: more than %u variants\n", MAXIMUM_VARIANTS);
                set.messages = words ? words : NOT_HELD;
                return set;
            }

            // Everything the jobs read is built here, single-threaded, from the set's arena.
            uint32_t base_count = description.program.define_count;
            uint32_t defines_per_variant = base_count + set.feature_count;
            program_t *programs = allocate_array<program_t>(&set_allocator, count);
            define_t *defines = allocate_array<define_t>(&set_allocator, (size_t)count * (defines_per_variant ? defines_per_variant : 1));
            uint32_t *define_counts = allocate_array<uint32_t>(&set_allocator, count);
            const char **labels = allocate_array<const char *>(&set_allocator, count);
            bool *included = allocate_array<bool>(&set_allocator, count);
            if (!programs || !defines || !define_counts || !labels || !included)
            {
                set.messages = NOT_HELD;
                return set;
            }
            const char *base_label = description.program.label ? description.program.label : (description.program.name ? description.program.name : "program");
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t values[MAXIMUM_FEATURES];
                variant_values(set.features, set.feature_count, index, values);
                included[index] = !description.filter || description.filter(description.filter_user_data, values, set.feature_count);
                if (!included[index])
                {
                    continue;
                }
                set.compiled_count++;
                define_t *variant_list = defines + (size_t)index * defines_per_variant;
                for (uint32_t define_index = 0; define_index < base_count; define_index++)
                {
                    variant_list[define_index] = description.program.defines[define_index];
                }
                define_counts[index] = base_count + variant_defines(set.features, set.feature_count, index, variant_list + base_count);
                char text[512];
                int length = snprintf(text, sizeof(text), "%s [", base_label);
                for (uint32_t feature_index = 0; feature_index < set.feature_count && length < (int)sizeof(text); feature_index++)
                {
                    length += snprintf(text + length, sizeof(text) - (size_t)length, "%s%s=%u", feature_index ? " " : "", set.features[feature_index].name, values[feature_index]);
                }
                if (length < (int)sizeof(text))
                {
                    snprintf(text + length, sizeof(text) - (size_t)length, "]");
                }
                labels[index] = string_duplicate(&set_allocator, text);
                if (!labels[index])
                {
                    set.compiled_count = 0;
                    set.messages = NOT_HELD;
                    return set;
                }
            }

            // Held whole: only now does the set say how many programs it holds, so a set refused above is never walked.
            set.programs = programs;
            set.variant_count = count;
            _variant_batch_t batch = {&description, &set, target, defines, define_counts, labels, included, defines_per_variant};
            jobs::parallel_for(jobs, set.variant_count, 1, _compile_variant_range, &batch); // no jobs context: runs on this thread

            set.ok = true;
            _messages_t messages = {};
            list_init(&messages.list, &set_allocator, 256);
            for (uint32_t index = 0; index < set.variant_count; index++)
            {
                if (!included[index] || set.programs[index].ok)
                {
                    continue;
                }
                set.ok = false;
                char header[600];
                snprintf(header, sizeof(header), "variant %u (%s):\n", index, labels[index]);
                _messages_append(&messages, header);
                _messages_append(&messages, set.programs[index].messages);
            }
            set.messages = _messages_text(&messages, "compile_variants: the variant set's messages could not be held\n");
            set.ok = set.ok && !messages.refused;
            return set;
        }

        void free(variant_set_t *set)
        {
            if (!set)
            {
                return;
            }
            for (uint32_t index = 0; index < set->variant_count; index++)
            {
                free(&set->programs[index]);
            }
            arena_free(&set->_arena);
            *set = {};
        }

        // **An app's values are asked against their features' counts**: a value at or past its count names
        // no variant, so null - not variant_index's assert trapping, or under an app's returning assert handler its
        // clamp handing back another variant's program. variant_index keeps that assert for a direct misuse.
        const program_t *variant(const variant_set_t &set, const uint32_t *values)
        {
            if (!set.programs)
            {
                return nullptr;
            }
            for (uint32_t feature_index = 0; feature_index < set.feature_count; feature_index++)
            {
                if (values[feature_index] >= _feature_radix(set.features[feature_index]))
                {
                    return nullptr;
                }
            }
            uint32_t index = variant_index(set.features, set.feature_count, values);
            return set.programs[index].ok ? &set.programs[index] : nullptr;
        }
    } // namespace shaders
} // namespace pyco
