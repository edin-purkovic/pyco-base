#pragma once
// internal.h - shared between the shader compiler's .cpp files. Never public.

#include "pyco_shaders.h"

namespace pyco
{
    namespace shaders
    {
        struct location_t
        {
            uint32_t line;
            uint32_t column;
        };

        // ---- tokens ----------------------------------------------------------------

        enum class token_kind_t : uint32_t
        {
            end_of_file = 0,
            identifier,
            int_literal,
            uint_literal,
            float_literal,
            at, // @
            left_parenthesis,
            right_parenthesis,
            left_brace,
            right_brace,
            left_bracket,
            right_bracket,
            comma,
            semicolon,
            dot,
            colon,
            question,
            plus,
            minus,
            star,
            slash,
            percent,
            assign,
            plus_assign,
            minus_assign,
            star_assign,
            slash_assign,
            percent_assign,
            and_assign,
            or_assign,
            xor_assign,
            shift_left_assign,
            shift_right_assign,
            equal,
            not_equal,
            less,
            greater,
            less_equal,
            greater_equal,
            logical_and,
            logical_or,
            logical_not,
            bitwise_not,
            bitwise_and,
            bitwise_or,
            bitwise_xor,
            shift_left,
            shift_right,
            increment,
            decrement,
        };

        struct token_t
        {
            token_kind_t kind;
            string_t text;
            location_t location;
            int64_t int_value;
            float64_t float_value;
        };

        // ---- types -----------------------------------------------------------------

        enum class type_kind_t : uint32_t
        {
            none = 0,
            void_type,
            scalar,
            vector,
            matrix,
            structure,
            texture2d, // texture2d_t and friends: scalar / rows carry the texel (float4; int4 / uint4 via texture2d_t<T>; float for depth textures)
            sampler,
            storage_buffer,    // storage_buffer_t<T>: scalar / rows / columns / structure describe the element
            storage_texture2d, // storage_texture2d_t<T>: scalar / rows describe the texel
        };

        struct struct_declaration_t;

        enum class texture_dimension_t : uint32_t
        {
            two_d = 0,
            two_d_array, // coordinates (u, v, layer)
            cube,        // a direction
            three_d,     // (u, v, w)
        };

        struct type_t
        {
            type_kind_t kind;
            scalar_t scalar;      // scalar / vector / matrix element
            uint32_t rows;        // vector length, matrix rows (1 for scalar)
            uint32_t columns;     // matrix columns (1 otherwise)
            uint32_t array_count; // 0 -> not an array
            struct_declaration_t *structure;
            bool readwrite;                // storage resources: _readwrite* variant
            bool depth;                    // texture2d: depth_texture2d_t (depth2d<float> / Texture2D<float>, sampling returns float); sampler: compare_sampler_t (SamplerComparisonState in HLSL)
            texture_dimension_t dimension; // texture2d / storage_texture2d kinds: array, cube or 3D variants
        };

        // ---- declarations ----------------------------------------------------------

        enum class annotation_t : uint32_t
        {
            none = 0,
            location,        // @location(n)      vertex input attribute
            position,        // @position         vertex output / fragment input
            target,          // @target(n)        fragment output
            vertex_id,       // @vertex_id        vertex input (uint)
            instance_id,     // @instance_id      vertex input (uint): the instance within the draw, from 0 on every backend
            record_index,    // @record_index     vertex input (uint): the draw's record - a per-instance attribute at graphics::RECORD_INDEX_LOCATION
            front_facing,    // @front_facing     fragment input (bool)
            uniform,         // @uniform(n)       uniform block slot
            texture,         // @texture(n)       texture slot
            sampler,         // @sampler(n)       sampler slot
            storage_buffer,  // @storage_buffer(n)
            storage_texture, // @storage_texture(n)
            compute,         // @compute(x, y, z) compute entry point, threadgroup size
            global_id,       // @global_id        compute input (uint3)
            local_id,        // @local_id         compute input (uint3)
            group_id,        // @group_id         compute input (uint3)
            local_index,     // @local_index      compute input (uint)
        };

        struct member_t
        {
            type_t type;
            string_t name;
            annotation_t annotation;
            uint32_t annotation_index;
            location_t location;      // the declaration's first token, which is what a diagnostic points at
            location_t name_location; // ... and its name, which is what a symbol is asked about
            uint32_t offset;          // uniform layout, valid when the struct is used in a uniform block
            uint32_t size;
        };

        struct struct_declaration_t
        {
            string_t name;
            list_t<member_t> members;
            location_t location;
            location_t name_location;
            uint32_t symbol;              // symbols.cpp: its index in the published table, and its members' base
            uint32_t first_member_symbol; //  ... consecutive from here, in declaration order
            uint32_t uniform_size;        // 0 until laid out for uniform use
            bool used_in_uniform;
            bool used;
            uint32_t index;
            uint32_t depth;   // 1 + its deepest struct member's, at most MAXIMUM_NESTING_DEPTH: what every type walk descends
            uint32_t scalars; // its members' together, at least 1 and at most MAXIMUM_TYPE_SCALARS: every size laid out from it fits 32 bits
        };

        struct uniform_declaration_t
        {
            string_t name;
            struct_declaration_t *structure; // synthesised from the block body
            uint32_t slot;
            location_t location;
            location_t name_location;
            uint32_t symbol;
            uint32_t index;
        };

        enum class resource_kind_t : uint32_t
        {
            texture2d = 0,
            sampler,
            storage_buffer,
            storage_texture,
        };

        struct resource_declaration_t
        {
            resource_kind_t kind;
            type_t type; // the resource type (element / texel / readwrite inside)
            string_t name;
            uint32_t slot;
            location_t location;
            location_t name_location;
            uint32_t symbol;
            uint32_t index;
        };

        // "shared T name[N];" - threadgroup memory, compute only
        struct shared_declaration_t
        {
            type_t type;
            string_t name;
            location_t location;
            location_t name_location;
            uint32_t symbol;
            uint32_t index;
        };

        struct expression_t;
        struct statement_t;
        struct function_t;

        enum class variable_kind_t : uint32_t
        {
            local = 0,
            parameter,
            constant,       // global const
            uniform_member, // bare uniform block member
            resource,       // global texture / sampler / storage resource
            shared,         // threadgroup memory
        };

        enum class parameter_qualifier_t : uint32_t
        {
            in = 0,
            out,
            inout,
        };

        struct variable_t
        {
            string_t name;
            type_t type;
            variable_kind_t kind;
            location_t name_location;
            function_t *function; // the one it is local to (a parameter's too); 0 for a global constant
            uint32_t symbol;
            bool is_constant;
            parameter_qualifier_t qualifier;
            uniform_declaration_t *block;
            uint32_t member_index;
            resource_declaration_t *resource;
            shared_declaration_t *shared;
            expression_t *initializer; // global constants
            location_t location;
        };

        struct parameter_t
        {
            type_t type;
            string_t name;
            parameter_qualifier_t qualifier;
            location_t location;
            location_t name_location;
            variable_t *variable;
        };

        // Backend functions the emitter writes ahead of the shader when an intrinsic has no
        // direct spelling on that target. The checker records the uses per function; the
        // entry point's reachable set decides what is emitted.
        enum class helper_t : uint32_t
        {
            atomic_compare_exchange = 0, // MSL: the strong compare-exchange over Metal's weak one
            firstbithigh,                // MSL: clz with the zero case, per rows
            firstbitlow,                 // MSL: ctz with the zero case, per rows
            frexp,                       // HLSL: int exponent and a signed mantissa, per rows
            pack_half2x16,               // HLSL: no built-in packing; one helper each
            unpack_half2x16,
            pack_unorm4x8,
            unpack_unorm4x8,
            pack_snorm4x8,
            unpack_snorm4x8,
            pack_unorm2x16,
            unpack_unorm2x16,
            pack_snorm2x16,
            unpack_snorm2x16,
            count,
        };
        constexpr uint32_t HELPER_COUNT = (uint32_t)helper_t::count;

        struct function_t
        {
            string_t name;
            type_t return_type;
            location_t name_location;
            uint32_t symbol;
            list_t<parameter_t> parameters;
            annotation_t annotation; // @target(n) on a fragment entry point, @compute(x, y, z) on a compute one
            uint32_t annotation_index;
            uint32_t threadgroup_size[3];
            statement_t *body;
            location_t location;
            uint32_t index;
            // analysis
            list_t<function_t *> callees;
            list_t<uniform_declaration_t *> used_blocks;
            list_t<resource_declaration_t *> used_resources;
            list_t<shared_declaration_t *> used_shared;
            bool checked;
            bool reachable;
            bool closure_done;
            bool closure_in_progress;
            bool is_entry;
            location_t fragment_only_location; // first use of a fragment-only feature, reported if reached from another stage's entry
            const char *fragment_only_reason;
            location_t compute_only_location;
            const char *compute_only_reason;
            uint8_t used_helpers[HELPER_COUNT]; // helper_t -> rows mask of the intrinsics this body uses that need one
        };

        struct module_t
        {
            list_t<struct_declaration_t *> structures;
            list_t<uniform_declaration_t *> uniform_blocks;
            list_t<resource_declaration_t *> resources;
            list_t<shared_declaration_t *> shared;
            list_t<function_t *> functions;
            list_t<variable_t *> constants;
        };

        // ---- expressions -----------------------------------------------------------

        enum class expression_kind_t : uint32_t
        {
            none = 0,
            literal_bool,
            literal_int,
            literal_uint,
            literal_float,
            identifier,
            member,           // first.name  (struct member after checking)
            swizzle,          // first.xyzw   (set by the checker from member)
            index,            // first[second]
            call,             // name(arguments) - resolved to function / constructor / intrinsic
            unary,            // operator first
            binary,           // first operator second
            assign,           // first operator second   (=, +=, ...)
            ternary,          // first ? second : third
            increment,        // ++first / first++ (postfix flag)
            initializer_list, // { arguments }
        };

        enum class call_kind_t : uint32_t
        {
            none = 0,
            function,
            constructor,
            intrinsic,
        };

        struct expression_t
        {
            expression_kind_t kind;
            location_t location;
            location_t text_location; // where `text` is: the same token for an identifier or a call, the name after the '.' for a member
            type_t type;              // set by the checker
            bool bool_value;
            int64_t int_value;
            float64_t float_value;
            string_t text; // literal spelling / identifier / member name / call name
            expression_t *first;
            expression_t *second;
            expression_t *third;
            list_t<expression_t *> arguments;
            uint32_t height; // 1 + its tallest child's, at most MAXIMUM_NESTING_DEPTH: what every walk of it descends
            token_kind_t operator_kind;
            bool postfix;
            // resolved
            variable_t *variable;
            call_kind_t call_kind;
            function_t *function;
            uint32_t intrinsic;
            uint32_t member_index;
            uint8_t swizzle[4];
            uint32_t swizzle_count;
            list_t<type_t> argument_types; // intrinsic: type each argument is converted to (scalar splat)
            bool atomic_shared;            // atomic intrinsics: the target lives in shared memory (else a readwrite storage buffer)
            uint32_t texture_component;    // gather: the texel component (0..3) the four values come from
        };

        // ---- statements ------------------------------------------------------------

        enum class statement_kind_t : uint32_t
        {
            none = 0,
            block,
            declaration,
            expression,
            if_statement,
            for_statement,
            while_statement,
            do_statement,
            return_statement,
            break_statement,
            continue_statement,
            discard_statement,
        };

        struct statement_t
        {
            statement_kind_t kind;
            location_t location;
            location_t name_location;         // a declaration's name, which is where its symbol is
            list_t<statement_t *> statements; // block
            type_t declared_type;             // declaration
            string_t name;
            bool is_constant;
            variable_t *variable;
            expression_t *expression; // declaration initializer / expression / return value
            statement_t *initializer; // for
            expression_t *condition;  // if / for / while / do
            expression_t *step;       // for
            statement_t *body;
            statement_t *else_body;
            uint32_t height; // 1 + its tallest child's, statement or expression, at most MAXIMUM_NESTING_DEPTH
        };

        // ---- what was resolved, for the symbol table (symbols.cpp) -----------------

        // One identifier the compiler resolved, recorded where it was resolved: the parser
        // records a type name and every declaration's own name, the checker records every use.
        // The declaration it names is kept as the pointer it already is - turning those into
        // indices is the published table's job, and it does it without a map because every
        // declaration carries the index it was given.
        struct use_t
        {
            location_t location;
            uint32_t length;
            symbol_kind_t kind;
            const void *declaration; // struct_declaration_t / uniform_declaration_t / resource_declaration_t / shared_declaration_t / function_t / variable_t
            uint32_t member_index;   // symbol_kind_t::member: into the struct's members
            const char *name;        // symbol_kind_t::swizzle: the components, `length` of them
            const char *type;        // ... the type they make, and
            const char *owner;       // ... the type they are of
            bool is_declaration;     // this occurrence is where the thing is declared
        };

        // ---- compiler state --------------------------------------------------------

        struct compiler_t
        {
            arena_t arena;
            allocator_t arena_allocator;
            uint8_t used_helpers[HELPER_COUNT]; // per helper_t, a rows mask (bit rows-1; bit 0 for the non-generic ones) over the entry's reachable functions
            allocator_t *allocator;             // &arena_allocator
            const char *name;
            stage_t stage;
            target_t target;
            string_t entry_point_name;
            // source after preprocessing (line numbers preserved)
            const char *source;
            uint32_t source_length;
            uint64_t macro_compares; // the preprocessor's name compares, every lookup's together: the seam a case CHECKs the table's bound by
            // lexer / parser
            list_t<token_t> tokens;
            uint32_t token_index;
            module_t module;
            // diagnostics
            list_t<char> messages;
            uint32_t error_count;
            uint32_t messages_dropped;    // lines `_error` could not hold, said where messages are handed out
            uint32_t messages_past_bound; // lines past MAXIMUM_SHADER_MESSAGES_BYTES, not kept, said where messages are handed out
            bool not_held;                // an allocation of the module was refused: said once, the compile fails, _error silent after
            // checker
            function_t *entry;
            bool entry_point_missing;
            // highest used slot + 1 per resource category of the entry point (SDL's counts)
            uint32_t sampler_slot_count;
            uint32_t readonly_storage_texture_slot_count;
            uint32_t readonly_storage_buffer_slot_count;
            uint32_t readwrite_storage_texture_slot_count;
            uint32_t readwrite_storage_buffer_slot_count;
            uint32_t uniform_slot_count;
            list_t<variable_t *> globals; // uniform members, resources, constants
            list_t<variable_t *> scope_variables;
            list_t<uint32_t> scope_marks;
            function_t *current_function;
            uint32_t loop_depth;
            // symbols: off unless the caller asked, because the uses are one entry per identifier
            // in the file and nothing but an editor wants them
            bool symbols;
            list_t<use_t> uses;
            list_t<variable_t *> variables; // every local and parameter, which no module table keeps
            // emitter
            list_t<char> output;
            uint32_t indent;
            bool output_too_large; // the text being made passed MAXIMUM_COMPILED_TEXT_BYTES: said once, nothing more written
            bool output_not_held;  // a room for the text being made was refused: said once, nothing more written, this entry fails
        };

        // ---- the symbol table (symbols.cpp) ----------------------------------------

        // Recorded only while `compiler->symbols` is on; every call is one `if` otherwise.
        void _use(compiler_t *compiler, location_t location, uint32_t length, symbol_kind_t kind, const void *declaration, bool is_declaration = false);
        void _use_member(compiler_t *compiler, location_t location, uint32_t length, struct_declaration_t *structure, uint32_t member_index, bool is_declaration = false);
        void _use_variable(compiler_t *compiler, location_t location, uint32_t length, variable_t *variable); // resolves what the scope entry stands for
        void _use_intrinsic(compiler_t *compiler, location_t location, uint32_t length, uint32_t index);      // into the intrinsic table
        void _use_swizzle(compiler_t *compiler, location_t location, string_t components, type_t result, type_t base);
        void _keep_variable(compiler_t *compiler, variable_t *variable); // a scope pops; the table still has to know it existed
        // Into `arena`, which is the program's: the tables outlive the compiler.
        // The table into `arena`, whole or not at all: a room refused anywhere answers {} with `*held`
        // false, and the program fails saying so - never a table a row short, never a symbol another's.
        symbols_t _build_symbols(compiler_t *compiler, arena_t *arena, bool *held);

        // ---- shared helpers (shaders.cpp) ------------------------------------------

        void _error(compiler_t *compiler, location_t location, const char *format, ...) PYCO_PRINTF_LIKE(3, 4);
        // Every allocation of the module goes through `compiler->allocator` and is asked: refused, it is said
        // once as "the shader could not be held" (_compiler_not_held) and the answer is null - each maker answers false or
        // nullptr as it does for an error, and every phase stops at its next loop.
        void _compiler_not_held(compiler_t *compiler);
        void _compiled_not_held(compiler_t *compiler);          // the compiled text's room refused: "the compiled shader could not be held", once an entry
        void *_arena_zeroed(compiler_t *compiler, size_t size); // zeroed; null when refused, said
        template <typename T>
        T *_new(compiler_t *compiler) { return (T *)_arena_zeroed(compiler, sizeof(T)); }
        string_t _intern(compiler_t *compiler, string_t text); // copies through compiler->allocator, null-terminated; {} when refused, said
        void _output(compiler_t *compiler, const char *text);
        void _output_string(compiler_t *compiler, string_t text);
        void _output_comment(compiler_t *compiler, string_t text); // as a `//` line comment's text: string_to_comment
        void _output_format(compiler_t *compiler, const char *format, ...) PYCO_PRINTF_LIKE(2, 3);
        void _output_indent(compiler_t *compiler);

        // ---- types (checker.cpp) ---------------------------------------------------

        uint32_t _texture_coordinate_rows(texture_dimension_t dimension);
        uint32_t _texture_size_rows(texture_dimension_t dimension);
        type_t _type_scalar(scalar_t scalar);
        type_t _type_vector(scalar_t scalar, uint32_t rows);
        type_t _type_matrix(uint32_t rows, uint32_t columns);
        type_t _type_element(type_t type); // strips the array
        bool _type_equals(type_t first, type_t second);
        bool _type_is_numeric(type_t type); // scalar / vector of int, uint, float (not array)
        bool _type_is_scalar_or_vector(type_t type);
        bool _type_is_resource(type_t type);                       // texture / sampler / storage resource
        type_t _storage_element_type(type_t type);                 // buffer element / texture texel type
        uint32_t _type_component_count(type_t type);               // scalars/vectors/matrices, not arrays
        const char *_type_name(compiler_t *compiler, type_t type); // for diagnostics, arena string
        const char *_scalar_name(scalar_t scalar);
        bool _parse_type_name(string_t name, type_t *type); // "float3", "float4x4", "int", ...

        // ---- passes ----------------------------------------------------------------

        bool _preprocess(compiler_t *compiler, const char *source, const define_t *defines, uint32_t define_count);
        bool _lex(compiler_t *compiler);
        bool _parse(compiler_t *compiler);
        bool _check(compiler_t *compiler);                // _check_module + _check_entry_point
        bool _check_module(compiler_t *compiler);         // declarations and every function body, once per module
        bool _check_entry_point(compiler_t *compiler);    // per entry (compiler->stage / entry_point_name): reachability, slot counts, stage-only rules
        bool _emit(compiler_t *compiler, string_t *text); // true: `text` the whole of it, its length the emitter's own; refused or past the bound, said, false
        // One entry of a checked module into `result`: `allocator` is what its rooms are asked of - null, the result's own arena;
        // the sweep hands in one over it. A room refused gives a failed result saying "the compiled shader could not be held".
        void _compile_entry(compiler_t *compiler, stage_t stage, const char *entry_point, allocator_t *backing, result_t *result, allocator_t *allocator);
        void _emit_cpp_uniforms(compiler_t *compiler, list_t<char> *output);

        // ---- uniform layout (layout.cpp) -------------------------------------------

        enum class layout_target_t : uint32_t
        {
            msl = 0,
            hlsl,
            cpp,
        };

        // Lays out a struct with pyco base's uniform rules (see docs/shader-language.md).
        // Returns false and reports an error when the struct contains a type that is not
        // allowed in a uniform block.
        bool _layout_uniform_struct(compiler_t *compiler, struct_declaration_t *structure, location_t use_location);
        bool _storage_element_layout(compiler_t *compiler, type_t element, location_t location, uint32_t *size);
        // Natural size/alignment a backend would give a member type; used to insert
        // explicit padding so every backend agrees with the pyco base layout.
        void _natural_layout(layout_target_t target, type_t type, uint32_t *size, uint32_t *alignment);

        // ---- intrinsics (checker.cpp / emit.cpp) -----------------------------------

        enum class intrinsic_family_t : uint32_t
        {
            unary_float = 0,         // genF -> genF
            unary_numeric,           // genN -> genN            abs, sign
            binary_float,            // genF, genF|s -> genF    pow, atan2, fmod
            binary_numeric,          // genN, genN|s -> genN    min, max
            clamp,                   // genN, genN|s, genN|s -> genN
            lerp,                    // genF, genF, genF|s -> genF
            smoothstep,              // genF|s, genF|s, genF -> genF (shape of the third)
            step,                    // genF|s, genF -> genF (shape of the second)
            mad,                     // genF, genF, genF -> genF
            dot,                     // vecF, vecF -> float
            cross,                   // float3, float3 -> float3
            length,                  // vecF -> float
            distance,                // vecF, vecF -> float
            normalize,               // vecF -> vecF
            reflect,                 // vecF, vecF -> vecF
            refract,                 // vecF, vecF, float -> vecF
            transpose,               // matrix -> matrix
            determinant,             // matrix -> float
            any_all,                 // genB -> bool
            is_nan_inf,              // genF -> genB
            as_float,                // genI|genU -> genF
            as_int,                  // genF|genU -> genI
            as_uint,                 // genF|genI -> genU
            sample,                  // texture2d_t, sampler_t, float2 -> float4      (fragment only; float for depth_texture2d_t)
            sample_level,            // texture2d_t, sampler_t, float2, float -> float4
            sample_compare,          // depth_texture2d_t, sampler_t, float2, float reference -> float (0 or 1 per sample, filtered)
            texture_size,            // texture2d_t -> uint2
            derivative,              // genF -> genF (fragment only)  ddx, ddy, fwidth
            load,                    // storage_texture2d_t<T>, uint2 -> T (read-only storage textures)
            store,                   // readwrite_storage_texture2d_t<T>, uint2, T -> void (compute only)
            barrier,                 // -> void (compute only)
            atomic,                  // atomic_add / min / max / and / or / xor / exchange (target, value [, original]) -> void (compute only)
            atomic_compare_exchange, // (target, compare, value [, original]) -> void (compute only)
            sample_bias,             // texture, sampler_t, coordinate, float bias -> float4 / float (fragment only)
            sample_grad,             // texture, sampler_t, coordinate, gradient, gradient -> float4 / float (gradients float2; float3 for cube and 3D)
            gather,                  // texture, sampler_t, coordinate [, component literal 0..3] -> float4 (one component of the 2x2 footprint; not 3D)
            unary_uint,              // genU -> genU            countbits, reversebits, firstbithigh, firstbitlow
            float_to_half,           // genF -> genU            f32tof16 (the half in the low 16 bits)
            half_to_float,           // genU -> genF            f16tof32
            pack,                    // floatN -> uint          pack_* (N = intrinsic_t::rows)
            unpack,                  // uint -> floatN          unpack_*
            ldexp,                   // genF, genI|s -> genF
            frexp,                   // genF, out genI -> genF  signed mantissa in [0.5, 1), exponent; (0, 0) for 0
            modf,                    // genF, out genF -> genF  fraction with the sign of x, integer part
            sincos,                  // genF, out genF, out genF -> void
        };

        struct intrinsic_t
        {
            const char *name;
            intrinsic_family_t family;
            const char *hlsl_name; // 0 -> same as name
            const char *msl_name;  // 0 -> same as name
            uint32_t rows;         // pack / unpack: the float vector's length
        };

        const intrinsic_t *_intrinsic_table(uint32_t *count);

        // The language's own words, in the compiler's order: the tables _check_name rejects a
        // declaration against and the intrinsic table above. `pyco-shaderc --keywords` writes
        // them into `pyco_base/src/text/psl_keywords.h` - the sorted, committed tables
        // `text::language_psl()` tokenises with, because libpyco-base cannot link this library -
        // and a `pyco-shaders-tests` case checks that header against these, so an editor and
        // the compiler cannot disagree about what a word is. One definition, in checker.cpp.
        const char *const *_keywords(uint32_t *count);   // reserved words, the literals excluded
        const char *const *_type_names(uint32_t *count); // void, the scalars, the vectors and the matrices _parse_type_name accepts
        const char *const *_resource_type_names(uint32_t *count);
        const char *const *_constants(uint32_t *count); // true, false
    } // namespace shaders
} // namespace pyco
