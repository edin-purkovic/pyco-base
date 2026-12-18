#pragma once
// pyco_base/src/text/internal.h - the text module's private state, shared by
// the files under pyco_base/src/text/: atlas.cpp (the context registry, the pages, entries,
// leases and compaction), face.cpp (stb_truetype behind one file: faces, metrics, the cmap
// and the advances, glyph rasterisation through shapes, quads, icons), system_face.cpp (a face
// the system has installed, read through the platform's text system), layout.cpp (UTF-8,
// shaping, measurement, line breaking, truncation, hit testing) and boundaries.cpp (the
// Unicode class tables: break opportunities, graphemes, words). Never public. What tests read
// - the keyed atlas seam, the built-in font data, the slow-path advance - is in ../internal.h.

#include "../internal.h"

namespace pyco
{
    namespace text
    {
        constexpr uint32_t PHASES = 3;                  // horizontal sub-pixel phases below PHASE_LIMIT
        constexpr float32_t PHASE_LIMIT = 32.0f;        // pixel sizes from here up get one phase: the bitmaps are large enough to read placed on the grid
        constexpr uint32_t NO_ENTRY = 0xffffffffu;      // no atlas entry; also "no face" in an entry's back-reference
        constexpr uint32_t SIZE_QUANTUM = 4;            // a bitmap's size is quantised to a quarter pixel, and is part of its key; an advance is at the size asked
        constexpr uint32_t CMAP_DIRECT_LIMIT = 0x10000; // codepoints below it go through a per-face table, filled a block at a time
        constexpr uint32_t CMAP_BLOCK = 256;
        constexpr uint32_t CMAP_BLOCK_COUNT = CMAP_DIRECT_LIMIT / CMAP_BLOCK;

        struct _shelf_t // one row of entries of about one height, filled left to right
        {
            uint32_t y;
            uint32_t height;
            uint32_t used; // pixels from the left, the padding included
        };

        struct _page_t
        {
            uint8_t *pixels; // page_size * page_size pixels of its set's kind, zero = nothing there
            uint64_t version;
            list_t<_shelf_t> shelves;
            uint32_t next_shelf_y; // where the next shelf opens
        };

        // **Two kinds of page, one packer**: coverage (R8) for outlines, paths and icons, and
        // premultiplied RGBA for color glyphs - a set each, opened, packed, evicted and repacked by the same code, an
        // entry living on one or the other. A color page is opened by the first color glyph, so a context that draws
        // none holds none. Premultiplied, since bilinear sampling of straight alpha bleeds dark fringes at an edge.
        struct _page_set_t
        {
            list_t<_page_t> pages;
            uint32_t maximum;
            uint32_t bytes_per_pixel; // 1: coverage; 4: premultiplied RGBA
        };

        struct _entry_t // one atlas entry: a glyph's, or a keyed one; a stable index, so a find in either map points at it across compactions
        {
            bool live;
            bool color;    // on a color page, premultiplied RGBA; else on a coverage page
            uint32_t page; // NO_PAGE for an empty entry: a space, an empty path
            uint32_t x, y, width, height;
            uint32_t frame;               // the compact() count it was last touched at
            uint64_t key;                 // its key in its map: a keyed entry's hash, or a glyph's packed key (_glyph_key)
            uint32_t face;                // a glyph's face (its pool index), which says the key is in `glyphs`; NO_ENTRY for a keyed entry
            int32_t bearing_x, bearing_y; // a glyph's bitmap offset from the snapped pen (x) and the baseline (y, down)
            uint32_t next_free;
        };

        struct _kern_subtable_t // a GPOS pair adjustment subtable of a 'kern' feature, in lookup order
        {
            uint32_t offset; // from the start of the face's bytes
            uint32_t lookup; // the lookup it belongs to: one match per lookup
        };

        // **Where a face's outlines, cmap, advances and metrics come from**: the font's own bytes,
        // parsed by stb_truetype, or the system's reading of a face it has installed - CoreText on macOS, which reads
        // what stb cannot (PingFang's `hvgl`, AAT tables). Only the source differs: either way the outline is filled by
        // `shapes`, at the same scale, phase and slant, into the same atlas.
        enum class _outlines_t : uint32_t
        {
            font_file = 0, // `data` is the font file, `info` its stb parse
            system,        // `system_font` is the platform's face; `data` is its GPOS table alone, or null
            none,          // `data` is a font file of bitmaps alone (CBDT): no outline, `info` null; its glyphs are its color table's
        };

        // **A font file's bytes, read bounds-checked**: a read past the end answers 0, so a damaged or a hostile file
        // reads as one that says nothing there. Read-only: any thread.
        struct _range_t // an inclusive range of code points, as boundaries.cpp's tables and the generated ones list them
        {
            uint32_t first, last;
        };

        // **UAX #9's types**, the generated tables' records and bidi.cpp's seam - internal until layout
        // has its visual runs and shapes the public surface. The 23 Bidi_Class values as words, Unicode's short
        // names beside them, left_to_right first so a zeroed one is valid.
        enum class _bidi_class_t : uint8_t
        {
            left_to_right = 0,       // L
            right_to_left,           // R
            arabic_letter,           // AL
            european_number,         // EN
            european_separator,      // ES
            european_terminator,     // ET
            arabic_number,           // AN
            common_separator,        // CS
            nonspacing_mark,         // NSM
            boundary_neutral,        // BN
            paragraph_separator,     // B
            segment_separator,       // S
            whitespace,              // WS
            other_neutral,           // ON
            left_to_right_embedding, // LRE
            left_to_right_override,  // LRO
            right_to_left_embedding, // RLE
            right_to_left_override,  // RLO
            pop_directional_format,  // PDF
            left_to_right_isolate,   // LRI
            right_to_left_isolate,   // RLI
            first_strong_isolate,    // FSI
            pop_directional_isolate, // PDI
        };
        struct _bidi_run_t // a run of code points of one bidi class, as unicode_tables.h lists them
        {
            uint32_t first, last;
            _bidi_class_t value;
        };
        struct _bidi_bracket_t // a paired bracket: its pair, and whether it opens
        {
            uint32_t codepoint, pair;
            bool opening;
        };

        // **A run of code points of one General_Category**, as unicode_tables.h lists them from
        // UnicodeData.txt: every category but unassigned (Cn), which is the table's absence. general_category() searches
        // them, and character_class() is derived from its answer.
        struct _category_run_t
        {
            uint32_t first, last;
            general_category_t value;
        };
        struct _uppercase_pair_t // a code point and its simple uppercase, as unicode_tables.h lists them
        {
            uint32_t codepoint, uppercase;
        };
        struct _case_fold_pair_t // a code point and its one-to-one fold (CaseFolding.txt's C), as unicode_tables.h lists them
        {
            uint32_t codepoint, folded;
        };
        struct _case_fold_expansion_t // a code point and its fold of two or three (CaseFolding.txt's F)
        {
            uint32_t codepoint;
            uint32_t folded[MAXIMUM_CASE_FOLD_CODEPOINTS]; // the unused ones 0
            uint32_t count;
        };

        struct _font_bytes_t
        {
            const uint8_t *data;
            uint32_t size;
        };
        inline uint16_t _read_u16(const uint8_t *data, uint32_t offset) { return (uint16_t)(((uint32_t)data[offset] << 8) | data[offset + 1]); }
        inline int16_t _read_i16(const uint8_t *data, uint32_t offset) { return (int16_t)_read_u16(data, offset); }
        inline uint32_t _read_u32(const uint8_t *data, uint32_t offset) { return ((uint32_t)_read_u16(data, offset) << 16) | _read_u16(data, offset + 2); }
        inline uint32_t _u8_at(const _font_bytes_t &font, uint32_t offset) { return offset < font.size ? font.data[offset] : 0; }
        inline uint32_t _u16_at(const _font_bytes_t &font, uint32_t offset) { return offset <= font.size && font.size - offset >= 2 ? _read_u16(font.data, offset) : 0; }
        inline int32_t _i16_at(const _font_bytes_t &font, uint32_t offset) { return offset <= font.size && font.size - offset >= 2 ? _read_i16(font.data, offset) : 0; }
        inline uint32_t _u32_at(const _font_bytes_t &font, uint32_t offset) { return offset <= font.size && font.size - offset >= 4 ? _read_u32(font.data, offset) : 0; }
        // **A count read from a font file is clamped to what the bytes after it can hold** - `record_size` bytes a
        // record from `at` - before anything loops over it or searches it: a damaged file claiming four billion
        // records would otherwise be walked four billion times, each read answering 0, under the text mutex. Every
        // count the readers take from a file goes through this one rule.
        inline uint32_t _count_within(const _font_bytes_t &font, uint32_t at, uint32_t record_size, uint32_t count)
        {
            uint32_t room = at <= font.size ? (font.size - at) / record_size : 0;
            return count < room ? count : room;
        }

        // tables.cpp: **the tables of a font file pyco base reads itself** - the table directory, the
        // cmap, hhea, hmtx, maxp and name - for every file face, with outlines or without. What a face's cmap and
        // metrics are is answered once, here.
        struct _font_tables_t
        {
            uint32_t font_offset;              // the face's table directory: 0 for a single face, a collection's face elsewhere
            uint32_t cmap;                     // the mapping subtable read, from the file's start: the full repertoire's (format 12) where there is one, else the BMP's (4), else 6 or 0
            uint32_t hmtx;                     // the table's start
            uint32_t metrics_count;            // hhea's numberOfHMetrics: glyphs past it share the last advance
            uint32_t glyph_count;              // maxp's, 0xffff where the file has no maxp (as stb_truetype reads it)
            int32_t ascent, descent, line_gap; // hhea's, font units, descent negative
            uint32_t cblc, cbdt, colr, cpal;   // the color tables' starts, 0 = absent (color.cpp reads them)
            uint32_t gsub;                     // the GSUB table's start, 0 = absent: an emoji sequence's ligatures (sequences.cpp)
        };
        uint32_t _table_offset(const _font_bytes_t &font, uint32_t font_offset, const char *tag);                                                                                // where a table starts, 0 = absent or not inside the file
        bool _read_font_tables(const _font_bytes_t &font, uint32_t font_offset, _font_tables_t *out);                                                                            // false: no cmap subtable this reads, or no hhea or hmtx
        uint32_t _cmap_glyph(const _font_bytes_t &font, uint32_t subtable, uint32_t glyph_count, uint32_t codepoint);                                                            // 0 = not mapped (or mapped past the last glyph)
        void _glyph_metrics(const _font_bytes_t &font, const _font_tables_t &tables, uint32_t glyph, int32_t *advance, int32_t *bearing);                                        // font units
        const uint8_t *_font_name(const _font_bytes_t &font, uint32_t font_offset, uint32_t platform, uint32_t encoding, uint32_t language, uint32_t name_id, uint32_t *length); // the record's bytes, as the name table stores them; null when it has none

        // One element of a glyph's outline as a source gives it: in font units, y up, about the pen and the baseline,
        // the points in the order `shapes` takes them (a quadratic's control then its end; a cubic's two controls then
        // its end), so one loop turns either source's elements into the path the rasteriser fills. No element closes a
        // subpath: the loop closes each at the next move and at the end.
        enum class _outline_command_t : uint32_t
        {
            move = 0,
            line,
            quadratic,
            cubic,
        };
        struct _outline_element_t
        {
            _outline_command_t command;
            float32_t x[3], y[3];
        };

        // system_face.cpp: the platform's side of a system face. What a face is read from at load, once, before its handle
        // is handed out; the font itself (`font`, a CTFontRef made at its units per em, so every length it answers is
        // in font units) is immutable, and every call on it below is safe from any thread.
        struct _system_face_t
        {
            void *font;
            uint32_t glyph_count;
            int32_t units_per_em;
            int32_t ascent, descent, line_gap; // font units; descent negative, as a font's tables say
            int32_t cap_height, x_height;
            int32_t underline_position; // below the baseline, positive
            int32_t underline_thickness;
            bool fixed_pitch;
            bool color;    // its color-glyphs trait: a color face is known by the trait, never by its name
            uint8_t *gpos; // its GPOS table, copied: read for kerning as a font file's bytes are; null when it has none
            uint32_t gpos_size;
            char postscript_name[128]; // what the pool knows it by: a hidden face (.SFHebrew) has one too
            bool refused;              // set with a false open: its room was refused, and said, not a face the system lacks
        };
        bool _system_open(allocator_t *allocator, const char *postscript_name, _system_face_t *out); // set_error and false when the system has no face of that name
        bool _system_open_font(allocator_t *allocator, void *font, _system_face_t *out);             // from a platform font the cascade answered with: a hidden face is never made by name
        void _system_release(void *font);
        uint32_t _system_glyph(void *font, uint32_t codepoint);                                  // 0 for none, as a cmap says
        bool _system_advances(void *font, uint32_t glyph_count, int32_t *advances);              // font units; false when its scratch was refused
        void _system_inked(void *font, uint32_t first, uint32_t count, uint8_t *inked);          // 1 where a glyph has an outline, for glyphs [first, first + count)
        bool _system_outline(void *font, uint32_t glyph, list_t<_outline_element_t> *elements);  // appended; nothing for a glyph without one; false when a push was refused
        uint32_t _system_sequence_glyph(void *font, const uint32_t *codepoints, uint32_t count); // the one glyph the system shapes a sequence into in this face (CoreText, a CTLine), 0 where it is not one glyph of it
        // One of its tables lent to `reader` while the system holds it, never copied (Apple Color
        // Emoji's sbix is 180 MB); false, the reader not called, where it has none. The bytes are bounded as a font's are.
        bool _system_table_read(void *font, uint32_t tag, void (*reader)(void *user_data, const _font_bytes_t &table), void *user_data);
        void _system_draw_glyph(void *font, uint32_t glyph, float32_t pixel_size, uint8_t *rgba, uint32_t width, uint32_t height, float32_t pen_x, float32_t baseline_y); // the system's drawing of a glyph, premultiplied, into a width x height canvas, the pen at (pen_x, baseline_y) from its top-left

        // **The system's cascade**: the face the system shows a codepoint in when none of the app's faces
        // has it - asked per base face, at the base's weight and slant, under the context's languages. Its platform's
        // side in system_face.cpp: CoreText on macOS (built), fontconfig on Linux and DirectWrite on Windows (written and
        // read, not compiled). An answer is a platform font (macOS: opened as a system face) or a file and a face of it
        // (elsewhere: loaded as a font file is); `identity` is what the pool knows it by, so it is loaded once.
        enum class _presentation_t : uint32_t
        {
            unspecified = 0, // the codepoint's own: what the platform answers it with alone
            text,            // VS15: never a color face
            emoji,           // VS16: a color face where there is one
        };
        constexpr uint32_t PRESENTATIONS = 3;
        struct _cascade_answer_t
        {
            void *font;     // macOS: a platform font, retained - the answer's own, hidden faces included
            char *path;     // elsewhere: the font file holding it, allocated
            uint32_t index; // ... and its face in a collection
            bool bold;      // its traits: what the asked weight and slant need not be synthesised for
            bool italic;
            char identity[1100]; // the PostScript name (macOS), or the file and the face ("path#index")
        };
        void *_system_cascade_create(allocator_t *allocator, void *base_font, bool monospace, bool bold, bool italic, const char *family, const char *languages); // null where the platform has none
        void _system_cascade_release(allocator_t *allocator, void *cascade);
        bool _system_cascade_answer(allocator_t *allocator, void *cascade, uint32_t codepoint, _presentation_t presentation, _cascade_answer_t *answer); // false: no face has it (a last-resort face is no answer)
        void _system_answer_release(allocator_t *allocator, _cascade_answer_t *answer);
        uint32_t _system_languages(char *out, uint32_t capacity); // the person's preferred languages, BCP 47, comma-separated; 0 when the platform says none

        // **The pick over a cached list** (shared, compiled on every platform so the halves no build here compiles do not
        // rot): the first candidate holding the codepoint, a color one skipped for text presentation - fontconfig's
        // sorted list on Linux. NO_ENTRY: none holds it.
        struct _cascade_candidate_t
        {
            bool color;
            bool bold;
            bool italic;
        };
        typedef bool (*_candidate_holds_t)(void *user_data, uint32_t candidate, uint32_t codepoint);
        uint32_t _cascade_pick(const _cascade_candidate_t *candidates, uint32_t count, uint32_t codepoint, _presentation_t presentation, _candidate_holds_t holds, void *user_data);

        // The cascade's answers for one base face: by plane, block and entry, each level allocated on its first
        // miss and published by its flag, so a base that misses only in the BMP holds one plane. An entry is 0 (not
        // asked), the answer's face index + 1, or CASCADE_NONE; written under the mutex with a release, read with an
        // acquire.
        constexpr int32_t CASCADE_NONE = -1;
        constexpr uint32_t CASCADE_PLANES = 17;
        constexpr uint32_t CASCADE_PLANE_BLOCKS = 0x10000 / CMAP_BLOCK;
        struct _cascade_block_t
        {
            atomic_int32_t entries[CMAP_BLOCK];
        };
        struct _cascade_plane_t
        {
            atomic_int32_t ready[CASCADE_PLANE_BLOCKS];
            _cascade_block_t *blocks[CASCADE_PLANE_BLOCKS];
        };
        struct _cascade_t
        {
            void *platform; // _system_cascade_create's: the base at its traits, under the languages
            atomic_int32_t ready[PRESENTATIONS][CASCADE_PLANES];
            _cascade_plane_t *planes[PRESENTATIONS][CASCADE_PLANES];
        };

        // **What a color system face's sbix table says**: each strike's ppem, and a bit a glyph
        // for whether the strike holds art for it - read from the table lent by the system as the face is published, the
        // table itself never kept (Apple Color Emoji's is 180 MB; this is a few kilobytes). One block: `strikes` ppems,
        // then `strikes` rows of `words` words of bits. Written before the face's handle is handed out, read lock-free.
        // **One face, many scales**: Apple draws its strikes' art at sizes of their own - 😀's ink
        // is 1.10 em at 20 ppem, 0.96 at 26 and 52, 1.00 at the others - so the reference ink measured at the largest
        // strike fits only the strikes drawn as it is. Each strike's own 😀 is measured at the strike's first use, under the
        // mutex, and its art is mapped onto the reference's em before it is resampled.
        struct _sbix_ink_t
        {
            bool measured;
            int32_t top;     // the strike's 😀 ink's top above the baseline, in strike pixels
            uint32_t height; // its rows; 0 where the strike has no 😀, which draws the strike as it is
        };
        struct _sbix_index_t
        {
            uint32_t *block;
            uint32_t strikes;
            uint32_t words;    // a strike's row: (glyph count + 31) / 32
            _sbix_ink_t *inks; // a strike each, under the mutex
            bool referenced;   // the reference ink was measured at a strike, `reference`: every other strike is mapped onto its ink
            uint32_t reference;
        };
        inline uint32_t _sbix_strike_ppem(const _sbix_index_t &index, uint32_t strike) { return index.block[strike]; }
        inline bool _sbix_art(const _sbix_index_t &index, uint32_t strike, uint32_t glyph) { return glyph / 32 < index.words && (index.block[index.strikes + strike * index.words + glyph / 32] >> (glyph % 32)) & 1u; }

        struct _face_t
        {
            bool active;
            face_t self;
            uint32_t index; // its pool index: the back-reference an entry keeps
            _outlines_t outlines;
            const uint8_t *data;
            size_t size;
            uint8_t *owned; // a built-in's decompressed bytes, or a system face's GPOS table, freed with the context
            size_t owned_size;
            void *info;            // the stbtt_fontinfo, face.cpp's alone: a font file's with outlines, null otherwise
            _font_tables_t tables; // a file face's (`font_file` or `none`): where its cmap and metrics are read
            void *system_font;     // the platform's face: a system face's, released with the context
            char *identity;        // what the cascade knows it by (a PostScript name, a file and a face); the root's, allocated
            bool color;            // a color face: its trait (a system face) or its color tables (COLR, CBDT, sbix, SVG)
            bool pixel_font;
            bool monospace;
            // A synthesised oblique borrows everything about glyph *identity* from the face it
            // was derived from - the parse, the cmap, the kerning, the bytes - and owns only the
            // shear and its own size tables, since those hold the atlas entries and a sheared
            // glyph is a different bitmap. `source` invalid: this face owns its own, and is the
            // only kind `_free_face` gives anything back for besides the tables. A synthesised
            // bold borrows the same things for the same reasons, and a **bold oblique is derived
            // twice** - so the chain is walked to its root rather than hopped once.
            face_t source;
            float32_t slant;  // tangent of the lean; 0 = upright
            float32_t weight; // a synthesised bold's dilation, in fractions of the em; 0 = undilated. Unlike the slant it changes **advances**, so the size tables carry it and `metrics` does too
            face_t fallback;
            uint32_t glyph_count;
            int32_t units_per_em;
            int32_t ascent, descent, line_gap; // font units; descent negative, as the font says
            int32_t cap_height, x_height;      // 0 = the face does not say
            int32_t underline_position;        // font units below the baseline, positive
            int32_t underline_thickness;
            int32_t monospace_advance;  // font units, when monospace
            uint16_t *cmap;             // CMAP_DIRECT_LIMIT entries: glyph + 1, 0 = not looked up yet
            atomic_int32_t *cmap_ready; // per block: 1 once its entries are filled (release), what readers acquire
            // **What a glyph's advance is made of, at no size**: its advance in
            // font units and whether it has an outline, per glyph. Built when the face is loaded,
            // before its handle is handed out, and never written again - read lock-free from any
            // thread. A derived face shares its root's by pointer (fixed allocations, so safe to);
            // only the root frees them. An advance at a size is these scaled (`_advance_of`); there
            // is no table per size, so nothing of a face grows with the sizes it is drawn at.
            const int32_t *advances; // font units
            // 1 where the glyph has an outline: the dilation of a synthesised bold skips an empty one. A font file's are
            // filled at load and `inked_ready` is null; a system face's are the system's answer, **asked a block of
            // CMAP_BLOCK glyphs at a time when a bold first needs one** and published through the block's flag as the
            // cmap is - all at once was 712 ms under the mutex for PingFang's 46 552 glyphs (a probe).
            uint8_t *inked;
            atomic_int32_t *inked_ready;
            // **The reference ink a color face is fitted by**: its U+1F600's ink, top and bottom in
            // font units (y up), or its ascent and descent where it has no color 😀 - measured once, on the root, when
            // the face is first fitted, and published by the flag; a derived face reads its root's.
            atomic_int32_t color_reference_ready;
            int32_t color_ink_top, color_ink_bottom;
            bool said_color_refused;                 // a color glyph past its bounds was refused in words: once a face, on the root
            bool said_ligature_budget;               // a sequence's match ran out of its budget: said once a face, on the root
            _sbix_index_t sbix;                      // a color system face's: which glyphs have art at which strikes, built as it is published
            map_t<uint64_t, int32_t> kerning;        // (left << 32 | right) -> font units; under the mutex
            list_t<_kern_subtable_t> kern_subtables; // GPOS pair adjustment, found at load; empty: stb's kern-table reader
        };

        struct _sequence_entry_t // one sequence the system shaped, and what into
        {
            uint32_t face; // its pool index
            uint32_t count;
            uint32_t codepoints[SEQUENCE_CODEPOINTS_MAXIMUM];
            uint32_t glyph; // 0: not one glyph
        };

        struct _text_context_t
        {
            bool active;
            context_t self;
            uint32_t context_id;
            allocator_t *allocator;
            mutex_t mutex;           // the pages, entries, keys, faces' tables and kerning, the leases
            uint32_t repacks;        // how often the pages were repacked: after one, every live entry may stand elsewhere (text::_repack_count)
            atomic_int32_t refusals; // rooms its doors were refused and answered, from any thread: what a ui frame asks before it writes geometry back
            uint32_t page_size;      // both sets' pages are square, this many pixels a side
            _page_set_t coverage;    // R8
            _page_set_t color;       // premultiplied RGBA, empty until the first color glyph
            list_t<_entry_t> entries;
            uint32_t free_entry; // free list through next_free; NO_ENTRY = none
            uint32_t live_entries;
            map_t<uint64_t, uint32_t> keys; // keyed entries: hash -> entry
            // A glyph's bitmap by its packed key - face, phase, glyph, quantised size (_glyph_key) -
            // exact, so a map of its own and never `keys`, whose keys are hashes a packed key could
            // meet. A face lives as long as its context, so a face's index names one face for the
            // life of this map. An eviction removes the key.
            map_t<uint64_t, uint32_t> glyphs;
            uint32_t frame;        // compact() calls so far: what touches stamp
            uint32_t open_frames;  // begin_frame leases held
            uint32_t consumers;    // the ui contexts drawing with it (_consumer): what the crowded eviction spares, in compactions
            bool pressure;         // the atlas grew past its first page, or an insert failed: compact evicts and repacks
            bool repack_owed;      // a repack was refused its room: the next compaction repacks though it evicts nothing
            bool crowded;          // its last page was opened, or an insert found no room: the next compaction evicts oldest first down to half the room
            bool said_full;        // "every page is full" was said since the last compaction: once a frame, not once a glyph
            bool said_foreground;  // a COLR glyph drawn as its outline for its foreground layer was said: once a context
            bool said_grid;        // a style asked for the grid on a face that is not monospace: once a context
            bool said_line_height; // a line height that is no number, negative or past LINE_HEIGHT_MAXIMUM, laid as 0: once a context
            // The system's answers for sequences, under the mutex: entries looked up by a hash of the face
            // and the codepoints, each holding both, so a collision is a miss and never another sequence's glyph.
            list_t<_sequence_entry_t> sequences;
            map_t<uint64_t, uint32_t> sequence_index; // hash -> the entry
            pool_t<_face_t> faces;
            face_t builtin[BUILTIN_FONT_COUNT];
            // The system's cascade: per base face, derived or not, made on its first miss and
            // published by its flag; the languages it is asked under; what has been asked of the platform, counted.
            bool no_system_fallback;
            char *languages; // BCP 47, comma-separated; allocated
            uint32_t languages_bytes;
            _cascade_t *cascades[MAXIMUM_FACES];
            atomic_int32_t cascade_ready[MAXIMUM_FACES];
            uint64_t cascade_asks; // under the mutex
            bool said_pool_full;   // "the pool is full" said once, never a glyph at a time
        };

        // atlas.cpp
        _text_context_t *_context(context_t context);                                                              // null for an invalid handle
        inline void _refused(_text_context_t *state) { atomic_add(&state->refusals, 1); }                          // beside each refusal a door said
        uint32_t _atlas_place(_text_context_t *state, uint32_t width, uint32_t height, const uint8_t *coverage);   // mutex held: a new entry holding the coverage on a page (an empty one for a zero size); NO_ENTRY + set_error when no page has room
        uint32_t _atlas_place_color(_text_context_t *state, uint32_t width, uint32_t height, const uint8_t *rgba); // mutex held: the same on a color page, width * height premultiplied RGBA pixels
        void _atlas_touch(_text_context_t *state, uint32_t entry);                                                 // mutex held: stamps the entry with the current frame

        // face.cpp
        bool _faces_init(_text_context_t *state); // false when the pool's room was refused
        void _faces_free(_text_context_t *state);
        _face_t *_face(_text_context_t *state, face_t face);                                 // null for an invalid handle
        uint32_t _glyph_index_of(_text_context_t *state, _face_t *face, uint32_t codepoint); // the face's cmap; lock-free once the codepoint's block is filled (a cold block is filled under the mutex, taken inside); no fallback
        // **The one door onto how wide a glyph is at a size**: the face's units
        // times the scale of the size as asked, and a synthesised bold's dilation at that size where
        // the glyph has ink - lock-free, any thread, and no table. Never the quantised size: that is
        // the bitmap's, and a measure at it was not proportional to the size.
        float32_t _advance_of(_text_context_t *state, _face_t *face, uint32_t glyph, float32_t pixel_size);
        float32_t _cell_of(const _face_t *face, float32_t pixel_size);                                                                         // a monospace face's cell at a size, dilated where it is emboldened; 0 for a face that is not monospace: `metrics`'s `advance` and the grid's, one answer
        uint32_t _quantise(float32_t pixel_size);                                                                                              // a size as the atlas keys it, in quarter pixels, never 0
        bool _glyph_path(_text_context_t *state, const _face_t *face, uint32_t glyph, float32_t scale, float32_t shift, shapes::path_t *path); // the outline in pixels about the pen and the baseline, y down, the face's slant applied; false, said, when its room was refused

        // color.cpp: **color glyphs** - what a file face's color tables hold of a glyph, drawn into
        // the atlas's color pages, and the one fit that sizes every color glyph against the style it was shaped under.
        enum class _color_kind_t : uint32_t
        {
            none = 0,   // no color: an outline glyph - or, in a face of bitmaps alone, the box
            bitmap,     // a CBDT strike's PNG
            layers,     // COLR v0 layers in CPAL palette 0's colors
            foreground, // COLR layers one of which is the text's own color (palette index 0xFFFF): drawn as its outline glyph in the text's paint, said once
            sbix,       // a system face's sbix art: drawn by the system at a strike's size, resampled as a CBDT bitmap is
        };
        inline bool _color_drawn(_color_kind_t kind) { return kind == _color_kind_t::bitmap || kind == _color_kind_t::layers || kind == _color_kind_t::sbix; } // drawn from a color page, at its fit
        _color_kind_t _color_glyph(_text_context_t *state, _face_t *face, uint32_t glyph);
        // The index of an sbix table (bounded as any font's bytes are), from `allocator`: empty where the table holds no
        // strike or the block cannot be had. `_sbix_index_load` asks the system for the face's own table and builds it.
        bool _sbix_index_build(allocator_t *allocator, const _font_bytes_t &table, uint32_t glyph_count, _sbix_index_t *index); // false when its room was refused
        bool _sbix_index_load(allocator_t *allocator, void *font, uint32_t glyph_count, _sbix_index_t *index);                  // false when its room was refused
        void _sbix_index_free(allocator_t *allocator, _sbix_index_t *index);
        uint32_t _sbix_ppem_for(const _sbix_index_t &index, uint32_t glyph, float32_t size); // the strike a size is drawn from: the smallest at or above it holding the glyph, else the largest that does; 0 for none
        // Mutex held. A system face's glyph drawn by the system at a strike's own ppem on a whole-pixel pen and baseline, its
        // ink cropped by alpha (premultiplied RGBA from the context's allocator; the caller frees it), and where the crop
        // stands from the pen and the baseline in strike pixels: what the reference ink and the rasteriser both draw from.
        bool _sbix_drawn(_text_context_t *state, _face_t *root, uint32_t glyph, uint32_t ppem, image_t *crop, int32_t *left, int32_t *top); // lock-free over the font's bytes
        struct _color_fit_t
        {
            float32_t size;    // the color face's em is drawn at this many pixels
            float32_t shift_y; // and moved down by this much from the baseline: the reference ink centred on the style's band
        };
        // The fit of a color face under a style: its reference ink as tall as the style's ascent plus descent, centred on
        // them. One answer for the shaper's advance and the quad's rectangle. `locked`: the caller holds the mutex.
        _color_fit_t _color_fit(_text_context_t *state, _face_t *face, face_t style_face, float32_t pixel_size, bool locked);
        // **Narrowed to `width`**: a color glyph is never drawn wider than its advance - on the grid its
        // cells, in proportional text its own fitted advance, which only a negative letter spacing or a kern narrows - and
        // stays centred on the band. A width of 0 or less is a glyph with no advance of its own, a mark drawn over its
        // neighbour, and keeps the fit whole. What the quad draws and what the shaper centres it by.
        _color_fit_t _color_fit_within(_text_context_t *state, _face_t *face, uint32_t glyph, face_t style_face, float32_t pixel_size, float32_t width, bool locked);
        float32_t _advance_under(_text_context_t *state, _face_t *face, uint32_t glyph, face_t style_face, float32_t pixel_size);                                                                           // a color glyph's at its fit, every other's `_advance_of`
        void _color_resample(const image_t &source, bool premultiplied, float32_t origin_x, float32_t origin_y, float32_t scale, uint8_t *out, uint32_t width, uint32_t height, int32_t left, int32_t top); // RGBA8 (straight, or premultiplied as the system draws) to premultiplied, area-weighted in linear light: `width` x `height` pixels from (left, top)
        // sequences.cpp: **emoji sequences** - a cluster of several codepoints drawn as the one glyph its
        // face makes of it: a font file's GSUB ligatures, read here; a system face's through the system, its answers kept.
        struct _ligature_work_t // what one match read: the budget's seam
        {
            uint32_t examined;
            bool exhausted; // the budget ran out: no match, whatever the font holds
        };
        uint32_t _gsub_ligature(const _font_bytes_t &font, uint32_t gsub, const uint32_t *glyphs, uint32_t count, _ligature_work_t *work); // the one glyph the ligature lookups make of the sequence, 0 where they leave more than one or the budget ran out
        uint32_t _sequence_glyph(_text_context_t *state, _face_t *face, const uint32_t *codepoints, uint32_t count);                       // 0: the cluster draws as its parts
        void _sequences_clear(_text_context_t *state);                                                                                     // mutex held: every kept answer forgotten
        uint32_t _rasterize_color_locked(_text_context_t *state, _face_t *face, uint32_t quantised, uint32_t glyph, _color_kind_t kind);   // mutex held: the glyph's color at the quantised size on a color page; NO_ENTRY + the error when it cannot be drawn
        uint64_t _glyph_key(uint32_t face_index, uint32_t quantised, uint32_t glyph, uint32_t phase);                                      // a glyph's bitmap's key in `glyphs`: exact, never 0
        int32_t _kerning_of(_text_context_t *state, _face_t *face, uint32_t left, uint32_t right);                                         // font units, cached under the mutex (taken inside)
        _face_t *_root_face(_text_context_t *state, _face_t *face);                                                                        // the bottom of a derivation chain: the face that owns the bytes, the parse, the cmap
        bool _load_cascade_face_locked(_text_context_t *state, _cascade_answer_t *answer, face_t *out);                                    // mutex held: an answer opened as a face, its identity set; false and the error set past MAXIMUM_FACES

        void _face_family(_face_t *face, char *out, uint32_t capacity); // a font file's family from its name table (16, else 1): what fontconfig and DirectWrite are asked by; empty when it says neither, and for a system face

        // cascade.cpp
        bool _set_languages_locked(_text_context_t *state, const char *languages);                                                            // mutex held: null, the person's own (_system_languages)
        uint32_t _cascade_glyph(_text_context_t *state, _face_t *base, uint32_t codepoint, _presentation_t presentation, _face_t **out_face); // 0: no system face has it, or the cascade is off
        void _cascades_free(_text_context_t *state);                                                                                          // mutex held: every answer let go, the faces kept

        // layout.cpp: the private forms of the seam ../internal.h declares for the solver
        bool _shape_into(_text_context_t *state, const text_style_t &style, string_t text, glyph_t *glyphs, uint32_t capacity, _shaped_t *out);
        bool _break_into(_text_context_t *state, const text_style_t &style, string_t text, glyph_t *glyphs, uint32_t *glyph_count, uint32_t glyph_capacity, const layout_options_t &options, line_t *lines, uint32_t line_capacity, vector2_t *size, float32_t *minimum_width, uint32_t *laid); // false, said, for refused scratch
        uint32_t _decode_previous(string_t text, uint32_t offset, uint32_t *codepoint);                                                                                                                                                                                                         // the offset of the codepoint ending at `offset` (0 at the start, codepoint 0)
        bool _is_extended_pictographic(uint32_t codepoint);                                                                                                                                                                                                                                     // Unicode's Extended_Pictographic (unicode_tables.h)
        bool _is_emoji_presentation(uint32_t codepoint);                                                                                                                                                                                                                                        // Emoji_Presentation: an emoji by default, without VS16
        bool _sequence_ignorable(uint32_t codepoint);                                                                                                                                                                                                                                           // a joiner, a variation selector or a tag character: removed from a sequence its face does not map it in
        bool _is_regional_indicator(uint32_t codepoint);                                                                                                                                                                                                                                        // U+1F1E6-1F1FF: a flag is a pair of them
        // bidi.cpp: **UAX #9** on one paragraph's code points, any thread, scratch memory only. A level
        // of BIDI_REMOVED is a character rule X9 removes (the embeddings, overrides, PDF and BN), which has no level and
        // no place in the order.
        enum class _bidi_direction_t : uint32_t
        {
            automatic = 0, // P2 and P3: the first strong character's, left to right where there is none
            left_to_right,
            right_to_left,
        };
        constexpr uint8_t BIDI_REMOVED = 0xff;
        _bidi_class_t _bidi_class(uint32_t codepoint); // every code point's, the @missing defaults included
        // The resolved levels of a paragraph (P2-P3, X1-X10, W1-W7, N0-N2, I1-I2), into `levels` (`count` of them), and its
        // paragraph level. `codepoints` are for N0's paired brackets, and may be null for classes alone, which pair none.
        // False, said, when its scratch is refused, `levels` unwritten.
        bool _bidi_resolve(const _bidi_class_t *classes, const uint32_t *codepoints, uint32_t count, _bidi_direction_t direction, uint8_t *levels, uint8_t *paragraph_level);
        // A line [begin, end) of a resolved paragraph: its levels after L1 into `line_levels` (end - begin of them), and
        // its visual order (L2), the indices of the characters not removed, left to right, into `order`; their count.
        uint32_t _bidi_line(const _bidi_class_t *classes, const uint8_t *levels, uint32_t begin, uint32_t end, uint8_t paragraph_level, uint8_t *line_levels, uint32_t *order);
        bool _is_east_asian_wide(uint32_t codepoint); // East_Asian_Width W or F (unicode_tables.h); below U+1100 none is, without a search
        // **The presentation a cluster asks**: a VS16 in it asks for an emoji, a VS15 for text; with
        // neither, its first codepoint's default. `*end` is the cluster's end where it may be a sequence, the codepoint's
        // own end otherwise. One rule for the shaper's faces and the grid's cells.
        _presentation_t _cluster_presentation(string_t text, uint32_t start, uint32_t codepoint, uint32_t after, uint32_t *end);
        uint32_t _grid_cells(uint32_t codepoint, _presentation_t presentation); // a grapheme's cells on the grid, by its first codepoint and the presentation it asks: 2 or 1

        // boundaries.cpp: **what the grapheme and word walks read** - a string, or a
        // buffer between two limits read through a window held here, never a copy of the line - so the
        // string functions and the editor's caret commands are one implementation. Nothing outside
        // [begin, end) is read: the string's whole, or a line without its ending. A walk reads only as
        // far as its answer needs, the window moving with it.
        constexpr uint32_t _TEXT_SOURCE_WINDOW = 1024; // bytes of a buffer held at a time
        struct _text_source_t
        {
            string_t text;          // the string form
            const buffer_t *buffer; // the buffer form
            uint32_t begin, end;    // the limits
            char window[_TEXT_SOURCE_WINDOW];
            uint32_t window_begin, window_length;
            uint64_t fetched; // bytes read into the window, every refill counted: what a walk read, which the cases bound
        };
        void _text_source(_text_source_t *source, string_t text);
        void _text_source(_text_source_t *source, const buffer_t &buffer, uint32_t begin, uint32_t end);
        void _text_source_line(_text_source_t *source, const buffer_t &buffer, uint32_t offset); // the line holding `offset`, without its ending
        uint8_t _source_byte(_text_source_t *source, uint32_t offset);
        uint32_t _source_decode(_text_source_t *source, uint32_t offset, uint32_t *codepoint);          // as decode
        uint32_t _source_decode_previous(_text_source_t *source, uint32_t offset, uint32_t *codepoint); // as _decode_previous
        uint32_t _source_next_grapheme(_text_source_t *source, uint32_t offset);                        // offsets are the source's: a buffer's, or the string's
        uint32_t _source_previous_grapheme(_text_source_t *source, uint32_t offset);
        bool _source_previous_grapheme_within(_text_source_t *source, uint32_t offset, uint32_t limit, uint32_t *start); // ... read back no further than `limit` bytes
        uint32_t _source_next_word(_text_source_t *source, uint32_t offset);
        uint32_t _source_previous_word(_text_source_t *source, uint32_t offset);
        void _source_word_at(_text_source_t *source, uint32_t offset, uint32_t *begin, uint32_t *end);
        bool _source_word_within(_text_source_t *source, uint32_t offset, uint32_t limit, uint32_t *begin, uint32_t *end); // ... no longer than `limit` bytes

        // buffer.cpp / undo.cpp / editor.cpp / keymap.cpp: the editing core. The public
        // surface is in pyco_base.h; these are the seams between its files.
        inline bool _same_set(caret_set_t first, caret_set_t second) { return first.generation != 0 && first.index == second.index && first.generation == second.generation; } // {} is no set, and equal to none
        uint32_t _next_generation();                                                                                                                                           // a generation for a handle of an editor's - a set's, a mark's, a bridge's - from one counter for the process, never 0
        void _undo_init(undo_t *undo, allocator_t *allocator);
        void _undo_free(undo_t *undo);
        void _undo_clear(undo_t *undo);
        // **The room a command's history needs, had before it opens**: a transaction, `carets` carets (those it
        // begins with and those it ends on), `edits` edit records and `bytes` of the pool - both what the edits take out
        // and what they put in. False and error() said, the history as it was; then begin, record and end hold.
        bool _undo_reserve(undo_t *undo, uint32_t carets, uint32_t edits, uint64_t bytes);
        void _undo_begin(undo_t *undo, caret_set_t set, undo_kind_t kind, const caret_t *carets, uint32_t count, float64_t time, float64_t interval); // opens a transaction, or extends the last one when the set, the kind and the interval allow
        void _undo_break(undo_t *undo, caret_set_t set);                                                                                              // a motion or a caret change of `set` ends the run its typing was joining
        void _undo_record(undo_t *undo, const buffer_t &buffer, uint32_t offset, uint32_t removed_end, string_t inserted);                            // asked before the edit: the removed bytes are read from the buffer
        void _undo_end(undo_t *undo, const caret_t *carets, uint32_t count, uint32_t limit);                                                          // closes it, drops it when it changed nothing, and trims the history to the limit
        void _undo_group_end(undo_t *undo, uint32_t limit);                                                                                           // the outermost editor_group_end: closes the one transaction every apply inside the group joined
        // One transaction replayed, backwards (undo) or forwards (redo): every edit it writes back is
        // appended to `written` in the order it was written, and the transaction is copied to
        // `stepped` - what the editor needs to put the carets of every set where they go. False,
        // and nothing written, at either end of the history or when the text has no room - past
        // its limit or refused, said by error(): the step's room is had before its first replay.
        bool _undo_step(undo_t *undo, buffer_t *buffer, bool backwards, list_t<edit_record_t> *written, undo_transaction_t *stepped);
        void _undo_truncate(undo_t *undo, uint32_t count); // keeps the first `count` transactions
        // The single-line strip and the caller's filter, which every insertion passes through. Not
        // pure: filter_t::accept is the app's and may be asked only once per insertion. False when
        // either declined the text - and `*refused` set as well, said by error(), when the strip's
        // room was refused.
        bool _editor_filter(const editor_t &editor, string_t inserted, string_t *out, bool *refused);
        bool _editor_paste_from(editor_t *editor, caret_set_t set, const char *text, size_t length, float64_t time); // the clipboard's paste from its C string and size_t length: a case hands it a text no clipboard need hold
        // editor_replace, with the length cap and the caller's `filter.accept` optionally left to
        // the caller. The single-line strip is **not** behind the flag - it is the buffer's
        // invariant, applied on every path, which is why `_strip_line_breaks` is split out of
        // `_filter`. A proposal asks the cap and the filter **once, up front, for every hunk** and
        // then applies them last first - which can carry the text past a cap the finished document
        // is inside, and where a hunk refused halfway through would break the all-or-nothing rule
        // that is the whole reason a proposal is one transaction.
        bool _editor_replace(editor_t *editor, caret_set_t set, uint32_t begin, uint32_t end, string_t text, bool honour_limits);
        // Replacements written as **one command** for `set` - one transaction, one move of every set
        // - in the order given, each in the coordinates the ones before it left: what editor_replace
        // writes one of, editor_apply_diff its edits and proposal_apply its hunks, last first. Every
        // set's carets are mapped, `set`'s included. The command's room - its limits, `honour_cap`
        // saying whether `maximum_length` is one, and its reservation - is asked here, once, for
        // all of them: false, nothing written, when it is refused.
        struct _replacement_t
        {
            uint32_t begin, end;
            string_t text;
        };
        bool _editor_replace_all(editor_t *editor, caret_set_t set, const _replacement_t *replacements, uint32_t count, bool honour_cap);

        // **The eager mapping**. Positions moved through a command's records exactly as
        // `map_offset` folds them one record after another, at the cost of a sweep: a command's
        // records run in one direction - ascending, each at or past where the one before it ended,
        // or descending, each ending at or before where the one before it began - and a run in one
        // direction moves a position by one binary search and the few records at it, never by
        // every record. A batch that changes direction is taken a run at a time. `positions` need
        // no order. `room` holds 2 * (count + 1) values: the sweep's tables, had before the command
        // wrote, so a settle allocates nothing. editor.cpp; reached directly by the
        // suite, which holds it to the fold.
        struct _mapped_t
        {
            uint32_t offset;
            map_side_t side;
        };
        void _map_positions(const edit_record_t *records, uint32_t count, _mapped_t *positions, uint32_t position_count, int64_t *room);

        // **`map_range`'s rule, said once** for the two things that map a range - the records
        // (`map_range`) and a bridge (`bridge_map_range`): the begin on the side that leaves text
        // written at it outside, an empty range's on the other, and a range whose every byte went
        // collapsed at its end and dropped. buffer.cpp and bridge.cpp.
        inline map_side_t _range_begin_side(uint32_t begin, uint32_t end) { return begin >= end ? map_side_t::before : map_side_t::after; }
        inline bool _range_mapped(bool empty, uint32_t from, uint32_t to, uint32_t *begin, uint32_t *end)
        {
            if (!empty && to <= from)
            {
                *begin = to;
                *end = to;
                return false; // every byte it named was removed
            }
            *begin = from;
            *end = maximum(to, from);
            return true;
        }

        // **The bridges**. A map is three lists of pieces, each covering every
        // offset from 0 on; `_bridge_map_add` composes records onto one - what each record does,
        // after what the map already did - a run at a time, so a command's records cost their count
        // and the map's pieces once a run, and any order is answered exactly; `_bridge_forward` and
        // `_bridge_backward` read it. Reached directly by the suite, which holds them to
        // `map_offset` and `unmap_offset` over random records. bridge.cpp.
        void _bridge_map_init(_bridge_map_t *map, allocator_t *allocator); // the identity
        void _bridge_map_free(_bridge_map_t *map);
        bool _bridge_map_add(_bridge_map_t *map, const edit_record_t *records, uint32_t count, allocator_t *scratch); // false when its room is refused: the map part composed, to be let go
        int64_t _bridge_forward(const _bridge_map_t &map, uint32_t offset, map_side_t side);
        int64_t _bridge_backward(const _bridge_map_t &map, uint32_t offset, bool *exact);
        bool _bridge_last(const _bridge_map_t &map, int64_t offset, map_side_t side, int64_t *out); // bridge_last_at, for one map
        void _bridges_settle(editor_t *editor);                                                     // the command's records onto the live map, while any bridge is held: editor.cpp's settle
        void _bridges_end(editor_t *editor);                                                        // every bridge ended and the live map back to the identity: set_text
        void _bridges_free(editor_t *editor);                                                       // and their storage: editor_free

        // **The buffer's limit, asked of an edit**, and the one rule every path asks: is
        // there room, within BUFFER_MAXIMUM_LENGTH, for what an edit puts in and takes out - in the
        // text, whose peak while the edit is applied is bounded by its length and everything put in,
        // and in the undo pool, which holds the bytes both ways. The add buffer, which keeps every
        // byte ever inserted, is not asked: buffer_insert compacts it when `_add_needs_compaction`
        // says so, and what the text uses of it is at most the text's length (2b). Pure, so the
        // suite asks both at their boundary values. buffer.cpp.
        bool _text_room(uint64_t length, uint64_t undo, uint64_t removed, uint64_t inserted);
        bool _add_needs_compaction(uint64_t added, uint64_t inserted);
        // The add buffer rebuilt in place from the pieces the text still uses: their starts and
        // the feeds' offsets rewritten, the text, the version and the journal untouched. Called by
        // the reservation at the limit; reached directly by the suite on a small buffer. False,
        // nothing moved, when the room to list the pieces is refused.
        bool _buffer_compact(buffer_t *buffer);
        uint32_t _count_feeds(string_t text); // its line feeds, at memchr's pace: what a reservation asks room for in a feed table
        // **What edits need, had before any of them is written**: room for `edits`
        // edits putting in `bytes` bytes holding `feeds` line feeds - the nodes (two an edit at
        // most: a split's two, or an erase's split and an insert's one), the add buffer and its
        // feed table, the journal's records - with the add buffer compacted first when it must
        // be. Each edit's own BUFFER_MAXIMUM_LENGTH is its caller's to ask. False and error()
        // said, the buffer as it was, when any of it is refused; then every buffer_replace those
        // edits make holds. buffer_replace asks it for one edit, the undo and the editor for a
        // whole step or command.
        bool _buffer_reserve(buffer_t *buffer, uint32_t edits, uint64_t bytes, uint64_t feeds);
        // Each of the buffer's lists brought down to exactly its length - nodes, journal, add buffer
        // and both feed tables - so the next edit's every record needs room the lists do not have.
        // Each through `list_shrink`: a refused one keeps that list as it was, its answer let go.
        void _buffer_trim_room(buffer_t *buffer); // the text_buffer_refusals case alone: a reserve always leaves room, so only this reaches a write at capacity
        // ... and an editor's: its buffer's, its history's four, its batch, its settle's workspace,
        // and each set's carets and pending closers. editor.cpp.
        void _editor_trim_room(editor_t *editor); // the text_editor_refusals case alone, for the same reason
        // **A command's room, asked and had before it writes**: the buffer's limit and
        // the undo pool's (and `maximum_length` too, over the finished text, where `honour_cap`),
        // then everything its writes and the settle after them need - the buffer's room for its
        // edits, the history's, the batch's records and the settle's workspace on the editor. Typing and paste cap at `maximum_length` instead and ask
        // it with false. False when any of it is refused, said by error() but for `maximum_length`,
        // which is a field's policy and no failure; nothing written either way. editor.cpp.
        struct _command_room_t
        {
            uint32_t edits;    // the edits it writes
            uint64_t removed;  // the bytes they take out
            uint64_t inserted; // ... and put in
            uint64_t feeds;    // the line feeds in what they put in
            uint32_t carets;   // the acting set's carets after it, at most: what the history keeps of them and the settle maps
        };
        bool _editor_reserve(editor_t *editor, caret_set_t set, const _command_room_t &room, bool honour_cap);

        // language.cpp / highlight.cpp: the descriptors and the incremental tokeniser. The public surface
        // is in pyco_base.h - what a lexer is built from among it; this is the seam between the two files.
        bool _language_tables_sorted(const language_t *language); // the spec scanner searches its word tables by bisection, so they must be sorted: checked once, where a language is bound

        // boundaries.cpp
        enum class _break_class_t : uint8_t
        {
            alphabetic = 0, // and everything unclassified
            space,          // break after, hangs at a line's end
            break_after,    // dashes, the soft hyphen: break after (a hyphen-minus is `hyphen`)
            hyphen,         // hyphen-minus: break after, unless a digit follows
            opening,        // no break after
            closing,        // no break before
            separator,      // , . : ; - no break before; no break after when between digits
            numeric,
            ideographic, // break before and after
            glue,        // no break on either side
            combining,   // no break before: attaches to what precedes it
            mandatory,   // a line break character
            zero_width,  // U+200B: break after, draws nothing
        };
        _break_class_t _break_class(uint32_t codepoint);
        bool _draws_nothing(uint32_t codepoint); // control characters and the format characters shaping keeps as zero-advance glyphs
        bool _is_whitespace(uint32_t codepoint);
        bool _is_word_character(uint32_t codepoint);
    } // namespace text
} // namespace pyco
