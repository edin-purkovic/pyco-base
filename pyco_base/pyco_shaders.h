#pragma once
// pyco_shaders.h - the pyco base shader compiler (libpyco-shaders.a).
//
// Compiles pyco base shader language (.psl, HLSL-flavoured, see docs/shader-language.md)
// to MSL (Metal) or HLSL (D3D12, compiled to DXBC by the system d3dcompiler).
// compile() does one entry point, compile_program() every entry point of a file
// from one parse. Results carry
// the text, reflection data (uniform member offsets, binding slots, resource counts)
// and diagnostics in "name:line:column: error: message" form.
//
// Follows pyco_base.h's conventions: structs only, zero is valid, allocators explicit.

#include "pyco_base.h"

namespace pyco
{
    namespace shaders
    {
        enum class stage_t : uint32_t
        {
            vertex = 0,
            fragment,
            compute,
        };

        enum class target_t : uint32_t
        {
            msl = 0,
            hlsl,
        };

        struct define_t
        {
            const char *name;
            const char *value; // 0 -> "1"
        };

        struct compile_description_t
        {
            const char *source; // null-terminated .psl text
            const char *name;   // for diagnostics, e.g. "cube.psl"; 0 -> "<source>". A message's `name:line:column:` prefix is these bytes as given: a caller that prints messages raw escapes them
            stage_t stage;
            target_t target;
            const char *entry_point; // 0 -> "vertex_main" / "fragment_main"
            const define_t *defines;
            uint32_t define_count;
            allocator_t *allocator; // backing for the result; 0 -> allocator_default()
        };

        // ---- reflection ----------------------------------------------------------

        enum class scalar_t : uint32_t
        {
            none = 0,
            boolean,
            int32,
            uint32,
            float32,
            structure, // nested struct or array of structs; see uniform_member_t::size / array_stride
        };

        struct value_type_t
        {
            scalar_t scalar;
            uint32_t rows;        // 1 scalar, 2-4 vector; matrix rows
            uint32_t columns;     // 1 unless matrix
            uint32_t array_count; // 0 -> not an array
        };

        struct uniform_member_t
        {
            const char *name; // nested struct members are flattened: "light.position"; one result's sum to MAXIMUM_REFLECTION_NAME_BYTES at most
            value_type_t type;
            uint32_t offset;
            uint32_t size;
            uint32_t array_stride; // 0 unless array
        };

        struct uniform_block_t
        {
            const char *name;
            uint32_t slot; // @uniform(slot) -> graphics::apply_uniforms(stage, slot, ...)
            uint32_t size;
            uniform_member_t *members;
            uint32_t member_count;
        };

        struct resource_t
        {
            const char *name;
            uint32_t slot;
        };

        struct sampled_texture_t
        {
            const char *name;
            uint32_t slot;
            value_type_t texel; // what sampling / load(...) returns: float4 unless declared texture2d_t<int4> / <uint4>, float for depth textures
        };

        struct stage_input_t
        {
            const char *name;
            uint32_t location; // vertex attribute location
            value_type_t type;
        };

        struct stage_output_t
        {
            const char *name;
            uint32_t target; // color target index
            value_type_t type;
        };

        struct storage_buffer_t
        {
            const char *name;
            uint32_t slot; // within its read-only / read-write category
            bool readwrite;
            value_type_t element;      // scalar_t::structure -> see members
            uint32_t element_size;     // stride
            uniform_member_t *members; // element struct members, flattened; 0 for scalar / vector / matrix elements
            uint32_t member_count;
        };

        struct storage_texture_t
        {
            const char *name;
            uint32_t slot;
            bool readwrite;
            value_type_t texel;
        };

        struct reflection_t
        {
            stage_t stage;
            uniform_block_t *uniform_blocks;
            uint32_t uniform_block_count;
            sampled_texture_t *textures;
            uint32_t texture_count;
            resource_t *samplers;
            uint32_t sampler_count;
            storage_buffer_t *storage_buffers;
            uint32_t storage_buffer_count;
            storage_texture_t *storage_textures;
            uint32_t storage_texture_count;
            stage_input_t *inputs; // vertex stage only
            uint32_t input_count;
            stage_output_t *outputs; // fragment stage only
            uint32_t output_count;
            // What graphics::shader_stage_description_t needs (highest used slot + 1).
            uint32_t uniform_buffer_slot_count;
            uint32_t sampler_slot_count;
            uint32_t storage_texture_slot_count;           // read-only
            uint32_t storage_buffer_slot_count;            // read-only
            uint32_t readwrite_storage_texture_slot_count; // compute only
            uint32_t readwrite_storage_buffer_slot_count;
            uint32_t threadgroup_size[3]; // compute only
            bool record_index;            // vertex only: the input struct has a @record_index member (graphics::shader_stage_description_t::record_index)
        };

        struct result_t
        {
            bool ok;
            bool entry_point_missing; // the only error was that the entry point does not exist (the file has no such stage)
            const char *text;         // MSL or HLSL source, null-terminated; 0 on failure
            size_t text_length;
            const char *entry_point; // function name to pass to the driver
            reflection_t reflection;
            const char *messages;     // diagnostics, one per line; never null after compile()
            const char *cpp_uniforms; // C++ declarations of every uniform block and the structs they use, padded to the pyco base layout (for generated headers)
            arena_t _arena;           // owns everything above
        };

        result_t compile(const compile_description_t &description);
        void free(result_t *result);

        // ---- programs: one .psl file, every entry point in it ---------------------
        // The file is compiled once (preprocess, parse, check); each entry point then gets
        // its own check and emit. compile_program() is pure - any thread, result owned by
        // the program - and make_shader() / make_compute_pipeline() create the graphics
        // objects from it on the main thread. The one-call overloads at the bottom do both
        // for the current device.

        struct entry_point_t
        {
            stage_t stage;
            const char *name;
            bool optional; // skip silently when the file has no such function (the defaults are optional)
        };

        // ---- what the compiler resolved ----------------------------
        // The symbol table and the resolved identifier occurrences: what an editor answers a
        // hover, a go to definition and a signature help from.
        //
        // **A name is not a symbol.** Two structs may both have a `position`, a local may spell
        // a global's name, and a word in a comment is not an identifier at all - so what is
        // published is not a table to look names up in but one **reference per identifier the
        // checker resolved**, pointing at the thing it named. A consumer asks about a *position*
        // and gets the answer the compiler already had; a position with no reference (a comment,
        // a keyword, whitespace) has no answer, which is the honest one.
        //
        // Produced only when `program_description_t::symbols` asks - a runtime compile pays
        // nothing for it - and produced even when the compilation failed, as long as there was a
        // module to walk: an editor's hover must not go dark for the seconds a file is half-typed.
        enum class symbol_kind_t : uint32_t
        {
            none = 0,
            structure,     // struct particle_t
            member,        // a struct's or a uniform block's member
            swizzle,       // .xy of a float4: not a declaration anywhere, but the one thing about it worth saying - what it is - cannot be seen at the use
            uniform_block, // uniform simulation { ... } @uniform(n)
            resource,      // a texture, a sampler, a storage buffer, a storage texture
            shared,        // threadgroup memory
            function,      // a function; an entry point is one
            parameter,
            variable,  // a local
            constant,  // a global const
            intrinsic, // a built-in function: named, with nowhere to jump to
        };

        struct symbol_t
        {
            symbol_kind_t kind;
            const char *name;
            const char *type;              // the type spelled: "float4", "particle_t", "readwrite_storage_buffer_t<particle_t>"; a function's return type; an intrinsic's family
            const char *owner;             // the struct, block or function it belongs to; 0 for a global
            const char *const *parameters; // a function's, spelled ("float2 uv"); 0 otherwise
            uint32_t parameter_count;      // ... or a struct's / block's member count
            uint32_t slot;                 // a uniform block's or a resource's binding slot
            uint32_t offset;               // a uniform member's offset in its block
            uint32_t size;                 // its size, or a block's / struct's uniform size; 0 = not laid out
            bool has_slot, has_offset;     // slot 0 and offset 0 are real, so the flags say whether they mean anything
            uint32_t line, column;         // its **name** in the source, 1-based as a diagnostic is; 0 = declared nowhere here (an intrinsic)
        };

        struct symbol_reference_t
        {
            uint32_t line, column; // 1-based, as a diagnostic's are
            uint32_t length;       // the identifier's bytes
            uint32_t symbol;       // into symbols_t::symbols
            bool declaration;      // this occurrence *is* where the symbol is declared
        };

        struct symbols_t
        {
            const symbol_t *symbols;
            uint32_t symbol_count;
            const symbol_reference_t *references; // sorted by line, then column
            uint32_t reference_count;
        };
        // The reference covering a position (1-based line and byte column), or 0.
        const symbol_reference_t *reference_at(const symbols_t &symbols, uint32_t line, uint32_t column);

        struct program_description_t
        {
            const char *source;
            const char *name;                  // for diagnostics, e.g. "cube.psl"; 0 -> "<source>"
            const char *label;                 // graphics label; 0 -> name
            const entry_point_t *entry_points; // 0 -> vertex_main, fragment_main and compute_main, whichever exist; listed ones must exist unless optional
            uint32_t entry_point_count;
            const define_t *defines;
            uint32_t define_count;
            allocator_t *allocator; // backing for the program; 0 -> allocator_default(). Not allocator_temporary() when it crosses threads
            bool symbols;           // fill program_t::symbols: what an editor answers hover, definition and signature help from
        };

        struct program_t
        {
            bool ok;
            target_t target;
            const char *label;
            result_t *entries; // one per compiled entry point, in request order; reflection.stage and entry_point say which
            uint32_t entry_count;
            const char *messages; // every diagnostic; never null after compile_program()
            symbols_t symbols;    // {} unless the description asked; owned by the arena, so it lives as long as the program
            arena_t _arena;
        };

        bool device_target(graphics::context_t graphics, target_t *target); // msl on Metal, hlsl on D3D12; false + error() otherwise
        program_t compile_program(target_t target, const program_description_t &description);
        void free(program_t *program);
        const result_t *find_entry(const program_t &program, stage_t stage, const char *name = nullptr); // first entry of the stage, or the named one; 0 if absent

        // The graphics-side artifact of a program: the same struct pyco-shaderc writes
        // into a generated header, so precompiled and runtime-compiled shaders meet the
        // graphics API the same way. Zero + error() when the program lacks the entry point(s).
        graphics::shader_description_t shader_description(const program_t &program, const char *vertex_entry_point = nullptr, const char *fragment_entry_point = nullptr);
        graphics::compute_pipeline_description_t compute_pipeline_description(const program_t &program, const char *entry_point = nullptr);

        graphics::shader_t make_shader(graphics::context_t graphics, const program_t &program, const char *vertex_entry_point = nullptr, const char *fragment_entry_point = nullptr);
        graphics::compute_pipeline_t make_compute_pipeline(graphics::context_t graphics, const program_t &program, const char *entry_point = nullptr);
        // graphics::reload from a program: same handles, every pipeline made from the shader rebuilt.
        bool reload(graphics::context_t graphics, graphics::shader_t shader, const program_t &program, const char *vertex_entry_point = nullptr, const char *fragment_entry_point = nullptr);
        bool reload(graphics::context_t graphics, graphics::compute_pipeline_t pipeline, const program_t &program, const char *entry_point = nullptr);

        // Compile for the current device and create in one call (main thread). The
        // program is freed again; use compile_program + make_* to keep it, to create
        // several pipelines from one file, or to compile on a worker.
        graphics::shader_t make_shader(graphics::context_t graphics, const program_description_t &description, const char *vertex_entry_point = nullptr, const char *fragment_entry_point = nullptr);
        graphics::compute_pipeline_t make_compute_pipeline(graphics::context_t graphics, const program_description_t &description, const char *entry_point = nullptr);

        // ---- variants: one file compiled for every combination of its features --------
        // A feature is a macro with a value range; the set is every combination (a mixed-
        // radix index, variant_index()), minus what the filter rejects. Each variant is a
        // program_t with the feature defines on top of the description's own. Compiled one
        // job per variant on a jobs context, or on the calling thread. Prefer a uniform
        // branch (an uber-shader) for anything the GPU can decide at runtime; variants are
        // for what changes the program's shape - vertex layout, outputs, resource sets.

        struct feature_t
        {
            const char *name;     // the macro, e.g. "SHADOWS"
            uint32_t value_count; // 0 -> boolean: undefined or defined as 1 (two variants); n -> defined as 0 .. n-1
        };

        typedef bool (*variant_filter_t)(void *user_data, const uint32_t *values, uint32_t feature_count); // false -> that combination is not compiled

        struct variant_set_description_t
        {
            program_description_t program; // source, name, label, entry points, defines (apply to every variant), allocator (thread-safe when compiled on jobs)
            const feature_t *features;
            uint32_t feature_count; // at most MAXIMUM_FEATURES
            variant_filter_t filter;
            void *filter_user_data;
        };

        struct variant_set_t
        {
            bool ok; // every compiled variant compiled
            feature_t features[MAXIMUM_FEATURES];
            uint32_t feature_count;
            program_t *programs;     // variant_count entries in variant_index() order; a filtered-out variant is zero
            uint32_t variant_count;  // every combination; 0 when the set was refused (past MAXIMUM_VARIANTS, or not held)
            uint32_t compiled_count; // the ones the filter kept
            const char *messages;    // every failed variant's diagnostics under a "variant N (A=1 B=2):" line, or why the set was refused; never null
            arena_t _arena;
        };

        uint32_t variant_count(const feature_t *features, uint32_t feature_count);                                      // product of the value counts (2 per boolean); 0 past MAXIMUM_VARIANTS: no set holds them
        uint32_t variant_index(const feature_t *features, uint32_t feature_count, const uint32_t *values);              // values[feature] -> index into programs; 0 past MAXIMUM_VARIANTS
        void variant_values(const feature_t *features, uint32_t feature_count, uint32_t index, uint32_t *values);       // the inverse
        uint32_t variant_defines(const feature_t *features, uint32_t feature_count, uint32_t index, define_t *defines); // the variant's defines (an off boolean is absent); returns how many
        variant_set_t compile_variants(target_t target, const variant_set_description_t &description, jobs::context_t jobs = {});
        void free(variant_set_t *set);
        const program_t *variant(const variant_set_t &set, const uint32_t *values); // 0 when filtered out or failed, or a value is at or past its feature's count

        // ---- the editor's provider ------------------------------------
        // The `.psl` half of `text::language_provider_t`: what the compiler knows about a shader
        // source, offered to `ui::code_editor` through the seam every language uses.
        //
        // `analyse` compiles the text with `compile_program` and publishes what came out - the
        // diagnostics parsed from `messages` ("name:line:column: error: text", with the column
        // converted from the compiler's count to bytes through the line itself), the reflection
        // the hover and the completions are answered from, and the bracket fold ranges. Given a
        // `jobs` context it compiles on a worker and hands the result back under a lock of its
        // own, published on the main thread at the next query - the editor's, every frame - so a
        // file that takes twenty milliseconds costs the frame nothing and no `jobs::update` is
        // needed for it to arrive; without one it compiles on the calling thread inside `analyse`.
        // The allocator is used from the worker as well: the default one, or one that is
        // thread-safe.
        //
        // `hover` and `definition` are answered from `program_t::symbols` - the compile it runs
        // asks for them - so they are about the thing at that *position*, not about the word
        // there: a name inside a comment is answered with nothing, and two members spelled alike
        // are two answers. `signature` finds the enclosing call lexically, which is what still
        // works while the arguments are half-typed, and resolves only the callee through the
        // table. `tokens` is null: it publishes no layer, and the editor's own lexer colors a
        // shader well.
        struct editor_provider_t
        {
            pyco::text::language_provider_t provider; // what ui::set_code_provider takes: &provider
            void *_state;
        };
        // `target` is what the diagnostics are produced for (a shader that only fails on one
        // backend fails in the editor too); `jobs` invalid = compile on the calling thread.
        void editor_provider(editor_provider_t *provider, target_t target, jobs::context_t jobs = {}, allocator_t *allocator = nullptr);
        void free_editor_provider(editor_provider_t *provider); // waits for a compilation in flight before it releases anything
    } // namespace shaders
} // namespace pyco
