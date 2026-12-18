#pragma once
// pyco_base/src/ui/components/editor/internal.h - what the code editor's files share:
// the document's private table, and the line map.
//
// The document and the view are the caller's structs and their public halves are in pyco_base.h;
// what is private is here - the provider's answers and the watermark they are mapped from, a
// view's folds and the index its per-line questions are answered from. Anchors and folds are marks
// of the editing core, moved by every edit. The line map is the view's, but it is pure
// arithmetic over per-line row counts and is checked headlessly like the dock's maths, so it
// lives beside the document rather than inside view.cpp.
//
// Everything here is built on the public core alone, as every other component is.

#include "../internal.h"

namespace pyco
{
    namespace ui
    {
        // **The code editor's scratch**: `allocator_temporary()`, unless a case has pointed it at an allocator of
        // its own - the case alone, so a sweep refuses what the editor's components ask of the frame's arena and nothing
        // the ui core asks of it. It changes which allocator, never a path. Main thread only, as the editor is.
        allocator_t *_code_scratch();
        void _code_scratch_set(allocator_t *allocator); // null: allocator_temporary() again

        // ---- the document's private table ------------------------------------------------

        // A run of lines, both ends **inclusive**: what the fold index is expressed in, since the
        // question asked of it is "is this line one of them" and half-open ends would answer that
        // with an arithmetic nobody reading it would check.
        struct _code_line_span_t
        {
            uint32_t first, last;
        };

        // ---- what a language provider brought -------------------------------------------
        //
        // One diagnostic as the document keeps it: byte offsets rather than a line and a column,
        // because that is what the edit journal moves, and the two strings copied, because the
        // provider's list is valid only until its next publish and this one has to survive
        // frames. `code_document_diagnostics` turns them back into line and column against the
        // text as it is *now*, which is the only coordinate system an app can act on.
        struct _code_diagnostic_t
        {
            uint32_t begin, end;
            pyco::text::severity_t severity;
            string_t message, code;
        };

        // The analysis in flight and the analysis in force. `sent` is what the provider was last
        // handed and is outstanding until it comes back; every answer names the version it was
        // computed at, which may be any version sent since - a compiler seconds behind a parser.
        // So **each version sent is kept** as its bridge to now: every
        // answer is in bytes of its version, and the provider, which holds that text, did
        // any conversion from lines - so nothing of the text is kept here but its length.
        struct _code_sent_t
        {
            uint64_t version;
            pyco::text::bridge_t bridge; // from the text sent at `version` to now
            uint32_t length;             // that text's length: what an answer about it is clamped to
        };
        struct _code_fold_bytes_t // a provider's fold range, in bytes of its version: its first line's start to its last line's end
        {
            uint32_t begin, end;
        };
        struct _code_fold_lines_t // ... placed: the lines it hides now, the head staying visible
        {
            uint32_t first_line, last_line;
        };
        struct _code_analysis_t
        {
            const pyco::text::language_provider_t *provider;
            uint64_t identity;  // what the provider is handed as `document`: the state's own address
            uint64_t sent;      // the version of the analyse that is out
            bool outstanding;   // ... and that it has not come back yet: the rule that keeps a slow provider from being asked every frame
            uint64_t settled;   // the version the delay is being measured for
            float64_t due;      // the frame time it may be sent at
            bool pending;       // there is a version waiting for the delay
            bool everything;    // the next request is "everything changed": the journal ran out under it
            uint64_t published; // the diagnostics' own version: what they were computed at
            // **The first look goes at once**: set where nothing has been asked of this
            // text yet - a provider set, the text replaced whole by a load or a reload - and cleared
            // when a request is sent. While it is set a version is due at once; the delay is for a
            // change, never for the first look. Not `everything`, which a journal run out under a
            // burst of typing sets too, and which must keep its delay.
            bool immediate;
            // **The version the live questions are asked in**: `sent` at the
            // moment the provider acknowledged it - at once for a provider that publishes no list,
            // and when a list reaches it for the others. Not `published`, which only a provider with
            // `diagnostics` ever writes: read from there, a provider with fold ranges alone, or with
            // neither list, was never asked a hover, a definition, a completion or a signature.
            uint64_t acknowledged;
            // **What was published is kept as it was said** - in bytes of its version - and placed
            // through that version's bridge: never moved, so never dropped for
            // the edits since. `diagnostics` and `folds` are what the rest of the editor reads, the
            // placed forms, derived again whenever the text or the publish has moved since.
            list_t<_code_diagnostic_t> taken;          // the diagnostics, in bytes of `published`, sorted by `begin`
            list_t<_code_fold_bytes_t> fold_bytes;     // the fold ranges, in bytes of `folds_published`
            list_t<_code_diagnostic_t> diagnostics;    // placed: in current coordinates, sorted by `begin`
            uint64_t placed_version;                   // the buffer version they were placed at
            uint64_t placed_serial;                    // and the publish they were placed from
            arena_t strings;                           // their messages, replaced whole at every publish
            list_t<pyco::text::diagnostic_t> reported; // what code_document_diagnostics hands back
            uint64_t reported_version;                 // the buffer version it was derived at
            uint64_t reported_serial;                  // and the publish it was derived from
            uint64_t serial;                           // moves on every publish taken, so a list replaced at one version is noticed
            list_t<_code_fold_lines_t> folds;          // placed: the provider's fold ranges, in current lines
            uint64_t folds_published;
            bool folds_answered; // it has published a set at all: its rule replaces the language's, an empty set included
            // The versions sent (above), as the analysis's own source: one taken at
            // every send, the oldest ended past ui::ANALYSIS_VERSIONS_HELD, and any ended once every
            // answer the provider gives has been published at it or later. Added at the first send.
            code_source_t source;
            uint64_t tokens_published[(uint32_t)pyco::text::token_layer_t::count]; // each layer's last version, 0 = none yet
        };

        // **A source's slot**: the versions it took, each held as its bridge to now,
        // and the one it last published for. The provider's sends are one source among them.
        struct _code_source_slot_t
        {
            list_t<_code_sent_t> versions; // in the order taken, the oldest first
            uint64_t published;            // the version it last published for; 0 = none
            uint32_t limit;                // the versions it may hold: ui::SOURCE_VERSIONS_HELD, or the provider's ui::ANALYSIS_VERSIONS_HELD
            // Its change ranges, the app's array read where it lies until its next
            // publish of them, in the bytes of `changes_version` - placed through that version's
            // bridge while the source holds it, and drawn as nothing once it does not.
            const code_change_range_t *changes;
            uint32_t change_count;
            uint64_t changes_version;
            bool changes_painted; // one carries a paint of its own: what keeps the lane where the theme has no color
            // Its styled ranges, by the same rule, in the bytes of `styles_version`.
            const code_style_range_t *styles;
            uint32_t style_count;
            uint64_t styles_version;
            uint32_t generation; // the handle's; 0 = a free slot
            uint32_t next_free;  // the free chain: the next free slot's index plus one, 0 = the end
        };

        // rows.cpp: **a line of any length as rows**. A line no longer than
        // CODE_ROW_BYTES is one row, the line; a longer one is ceil(length / CODE_ROW_BYTES) rows, row k
        // beginning at the first cluster boundary at or after k times the bound - found from the
        // line's length and a cluster's read, never by walking the line. A cluster longer than the
        // bound lies whole in the row it begins in, and the row after it is empty.
        struct _code_row_t
        {
            uint32_t line, row; // the line, and which of its rows: 0 for a line that is one
            uint32_t line_begin;
            uint32_t begin;    // the row's first byte
            uint32_t text_end; // past its last byte of text: the next row's first, or the line's end before its ending
            uint32_t end;      // what it draws to: the next row's first, or - the last row - where the next line begins, the ending included
            bool last;
        };
        // The row starts a view keeps: sorted by line, then row, at most
        // CODE_ROW_STARTS, each a start in the buffer at `version` - carried to a later one for the
        // starts before the first offset an edit since touched.
        struct _code_row_start_t
        {
            uint32_t line, row, start;
        };
        struct _code_row_starts_t
        {
            list_t<_code_row_start_t> known;
            uint64_t version;
        };
        // wraps.cpp: a long line's wrapped rows - per long line a view has seen, a
        // Fenwick tree over its byte-rows' visual rows, seeded by ceil(bytes / columns) and set as
        // each byte-row is laid out; at most CODE_WRAP_TREES, the one farthest from the lines shown let go.
        struct _code_wrap_tree_t
        {
            uint32_t line;               // the line, at `version`
            uint32_t line_begin, length; // ... its first byte and its text's length then
            uint32_t rows;               // its byte-rows
            uint32_t columns;            // the columns it was seeded for
            uint64_t version;
            uint32_t *tree;
            uint32_t capacity;
        };
        struct _code_wraps_t
        {
            allocator_t *allocator;
            list_t<_code_wrap_tree_t> trees;
        };
        void _code_wraps_init(_code_wraps_t *wraps, allocator_t *allocator);
        void _code_wraps_free(_code_wraps_t *wraps);
        void _code_wraps_clear(_code_wraps_t *wraps);
        uint64_t _code_wraps_bytes(const _code_wraps_t &wraps); // what the trees hold, for the cases
        // The line's tree, brought to the buffer through the journal and seeded again for other columns;
        // made, seeded, when `make` and there is none - letting go, where they are all taken, the one
        // farthest from the lines shown. Null where the view does not wrap (columns 0).
        _code_wrap_tree_t *_code_wraps_find(_code_wraps_t *wraps, const pyco::text::buffer_t &buffer, uint32_t line, uint32_t columns, bool make, uint32_t shown_first = 0, uint32_t shown_last = 0);
        uint32_t _code_wrap_estimate_sum(uint32_t length, uint32_t columns); // a long line's visual rows with nothing laid out
        // A copy of a tree in `scratch`, brought to the buffer's version by the carry the view's own trees
        // take - what a question reads, writing nothing of the view's. False where the carry lets it go.
        bool _code_wrap_carried(const _code_wrap_tree_t &tree, const pyco::text::buffer_t &buffer, allocator_t *scratch, _code_wrap_tree_t *copy);
        uint32_t _code_wrap_before(const _code_wrap_tree_t &tree, uint32_t row); // the visual rows of the byte-rows before `row`
        uint32_t _code_wrap_rows(const _code_wrap_tree_t &tree, uint32_t row);
        uint32_t _code_wrap_total(const _code_wrap_tree_t &tree);
        void _code_wrap_set(_code_wrap_tree_t *tree, uint32_t row, uint32_t rows);
        uint32_t _code_wrap_find(const _code_wrap_tree_t &tree, uint32_t visual, uint32_t *sub); // the byte-row holding the line's visual row, and the row inside it

        void _code_row_starts_init(_code_row_starts_t *starts, allocator_t *allocator);
        void _code_row_starts_free(_code_row_starts_t *starts);
        void _code_row_starts_clear(_code_row_starts_t *starts);
        uint32_t _code_line_text_end(const pyco::text::buffer_t &buffer, uint32_t line); // where its text ends, before its ending
        uint32_t _code_row_count(const pyco::text::buffer_t &buffer, uint32_t line);
        // A row and the row an offset is in, found through a view's kept starts where `starts` is given,
        // and kept there when `keep` - a question reads them and writes nothing.
        _code_row_t _code_row(const pyco::text::buffer_t &buffer, uint32_t line, uint32_t row, _code_row_starts_t *starts = nullptr, bool keep = true);
        uint32_t _code_row_at(const pyco::text::buffer_t &buffer, uint32_t line, uint32_t offset, _code_row_starts_t *starts = nullptr, bool keep = true); // the row an offset of the line is in: a row's first byte is its own, the line's end the last row's
        _code_row_t _code_whole_row(const pyco::text::buffer_t &buffer, uint32_t line);                                                                    // the line as one row, however long: a line the view wraps
        bool _code_row_holds(const _code_row_t &row, uint32_t offset, uint32_t line_count);                                                                // the offset is in the row, as a caret is drawn there

        struct _code_reload_job_t; // document.cpp: what a reload's job and the document share

        // **The file as the document last read or wrote it**: what a save asks
        // the disk about, so that it never writes over a change it has not seen. `path` null: no file
        // known - a new text, or a document never loaded.
        struct _code_disk_t
        {
            char *path;                           // as it was given, from the state's allocator
            char *place;                          // the same place as filesystem names it (document.cpp's _code_place), or null
            pyco::filesystem::file_stamp_t stamp; // of the descriptor read, or of what the save left
            uint64_t hash;                        // wyhash_64 of the bytes on disk, before any conversion, the mark included
            bool racy;                            // the stamp cannot be told from a write in its own tick: the next save hashes the disk
        };

        struct _code_document_t
        {
            allocator_t *allocator;
            string_t original;                   // the file's bytes, borrowed by the piece table; freed after the buffer has let go of them
            pyco::text::token_t *tokens;         // one line's tokens, reused: what the fold questions are answered over
            uint32_t token_capacity;             // ... how many it holds: grown to what a line needs, at most a token a byte of the bound
            _code_analysis_t analysis;           // the provider, the debounce, and what it published
            list_t<_code_source_slot_t> sources; // free slots are zeroed and chained through `next_free`
            uint32_t free_source;                // the first free slot's index plus one, 0 = none
            // Moves when the language changes: every view's folds were the old language's ranges and
            // go, the next time each view's folds are asked about - the document cannot reach its
            // views, and each view compares this with what it folded under.
            uint64_t fold_epoch;
            _code_disk_t disk;
            _code_reload_job_t *reload;       // the reload begun and not yet asked for (document.cpp), null for none
            code_reload_status_t reload_said; // superseded, said once by the next code_reload when no reload runs
        };

        // **A view's folds**: range marks of the document's editor, owned by the
        // view's caret set, so every edit moves them at once and they go with the view. A fold is
        // the byte range it hides: its head line and its last hidden line are derived from the
        // ends, so they cannot drift from the text, and a fold whose range an edit removed, or
        // left on one line, is dropped - there is nothing left to hide.
        //
        // **Sorted by `begin`**, a property the set keeps rather than an accident of insertion
        // order: a fold's `begin` *is* its head line's first byte, so "is there a fold at this
        // line" is a binary search once the line is an offset, and the hidden union below is one
        // forward pass instead of a sort. Every edit maps the ends monotonically, so the order
        // survives; a removal shifts rather than swaps.
        //
        // The set **in lines**, derived: what the two per-line questions are answered from. They
        // are asked once per visible line by the row loop, the draw and the gutter, and answering
        // them from the byte ranges costs two piece-table descents per fold per line - measured at
        // 12 ms a frame over four thousand folds. Derived once instead and read by two binary
        // searches over plain integers, keyed on the two versions it derives from and rebuilt when
        // either moves. In the view and not the window's store, because `code_line_hidden` is
        // asked headlessly, with no frame. It is built in lines rather than read off the offsets
        // because **the offsets are the truth and the lines are what changes under them**: `begin`
        // maps behind text typed at it, so it tracks the byte the fold began at and not a line
        // boundary - which is what carries a fold onto the line below when a newline is typed in
        // front of its brace.
        // A fold a restored view asked for whose block cannot be told yet - its provider has not
        // published, or the highlighter has not reached it: its range as a mark the
        // view owns, so edits move it, and the fingerprints of its two lines, so that it is judged
        // by the rule a restore judges every fold by once it can be, and made or dropped then.
        struct _code_pending_fold_t
        {
            pyco::text::mark_t mark;
            uint32_t head_fingerprint, last_fingerprint;
        };

        struct _code_view_folds_t
        {
            allocator_t *allocator;               // the document's, which the view's first fold was made with
            list_t<pyco::text::mark_t> folds;     // sorted by `begin`
            list_t<uint32_t> heads;               // the head line of each fold, parallel to `folds`
            list_t<_code_line_span_t> hidden;     // the union of the lines they hide, disjoint and sorted
            uint64_t built_buffer, built_version; // what the two were built at
            bool built;                           // ... and that those mean something
            uint64_t version;                     // moves whenever the set changes - a fold made, unfolded, or dropped because its text went
            uint64_t epoch;                       // the document's fold epoch the set was made under
            list_t<_code_pending_fold_t> pending; // folds a restore is waiting to judge, in no order
            // The token bound the set was last judged under, and the folds a change of it left to judge
            // again: marks of `folds`, shown while they wait, kept if the text still
            // gives the block they hide and dropped if not. A view compares this with the document's
            // bound when its folds are next asked about, as it does the epoch - however many changes
            // it missed, only the lines longer than the smaller of the two read otherwise.
            uint32_t bound;
            list_t<pyco::text::mark_t> rejudge;
            // What the pending were last judged at - the text and the highlighter's frontier - so
            // they are judged again only once one of them moved, or once a publish they waited for
            // came (the pass records nothing while one is awaited).
            uint64_t judged_buffer;
            uint32_t judged_frontier;
            bool judged; // ... and that those mean something: a fold given to judge again is judged at once
        };
        void _code_view_folds_free(code_view_t *view);

        // Whether a block starts on a line (`code_fold_at`'s question), with the answer it has when
        // it cannot be told yet: the highlighter has not reached the lines the walk needs.
        enum class _code_fold_answer_t : uint32_t
        {
            no_block = 0,
            block,
            not_yet,
        };
        _code_fold_answer_t _code_fold_decide(code_document_t *document, uint32_t line, uint32_t *last_line, bool advance); // `advance`: the walk may drive the highlighter
        uint32_t _code_line_fingerprint(const pyco::text::buffer_t &buffer, uint32_t line);                                 // FNV-1a of the line's text without its newline
        // A fold a restore asks for, by the restore's rule: made where the head line and the last
        // still read as they did and the text still gives that block there; held pending where the
        // block cannot be told yet; else dropped. False, said, where its room was refused - which a read
        // that had `_code_view_folds_room` first never meets.
        bool _code_fold_restore(code_document_t *document, code_view_t *view, uint32_t head, uint32_t last, uint32_t head_fingerprint, uint32_t last_fingerprint);
        // The room for `count` restored folds, had before a read touches the view: the view's folds
        // made, the set and the pending set with room for all of them - their marks are the read's to ask. False with
        // nothing of the view's changed; the read says it.
        bool _code_view_folds_room(code_document_t *document, code_view_t *view, uint32_t count);
        void _code_view_folds_clear(code_document_t *document, code_view_t *view); // every fold and pending fold, and their marks
        // `fold_code`, with `refused` (may be null) telling a refused room - said - from "nothing to fold here": what a
        // loop over lines stops at, so one gesture says it once.
        bool _code_fold_line(code_document_t *document, code_view_t *view, uint32_t line, bool folded, bool *refused);
        // The farthest line the view's folds held for the highlighter need it to reach - the walk's
        // last line for each - or false when none is held for it: none held, or held for a provider's
        // publish. What a drawn view drives its frontier toward, besides what it shows.
        bool _code_view_folds_reach(code_document_t *document, code_view_t *view, uint32_t *line);

        // ---- the line map ------------------------------------------------------------------
        //
        // Logical line -> visual position, with folds and wrapped heights: a Fenwick tree over
        // per-line visual row counts (0 for a hidden line, 1 for an unwrapped one, n for a
        // wrapped one). Both directions are O(log n), which is what lets a view at the end of a
        // million lines place its rows without walking anything. One row height for every row -
        // a monospace editor has no reason to vary it - so the map stays integers.
        //
        // Wrapped counts are known only for lines that have been laid out; the map keeps 1 for a
        // line it has not seen and the view corrects a visible line's count the frame its
        // paragraph says otherwise, which moves the rows below it in the same solve. That is the
        // honest answer to wrapping a million lines, and without wrap the map is exact by
        // construction.
        struct _line_map_t
        {
            allocator_t *allocator;
            list_t<uint32_t> rows; // per logical line
            list_t<uint32_t> tree; // the Fenwick tree over `rows`, 1-based: tree[i] sums rows[i - lowbit(i) .. i - 1]
            uint32_t total_rows;
            // The tree no longer matches the array: a splice that changed the line count shifted
            // every index above it, and a Fenwick node is defined by the indices it covers. Only
            // a splice sets it and only `_line_map_rebuild` clears it; `rows` and `total_rows`
            // stay exact throughout, so what is stale is the two O(log n) lookups and nothing
            // else - and both of them assert on it rather than answering from a tree that is
            // about a different array.
            bool tree_stale;
        };

        void _line_map_init(_line_map_t *map, allocator_t *allocator);
        void _line_map_free(_line_map_t *map);
        bool _line_map_reset(_line_map_t *map, uint32_t lines); // every line one row; false, the map empty, when its room was refused
        inline uint32_t _line_map_lines(const _line_map_t &map) { return map.rows.length; }
        uint32_t _line_map_rows(const _line_map_t &map, uint32_t line);          // 0 past the end
        void _line_map_set_rows(_line_map_t *map, uint32_t line, uint32_t rows); // O(log n)
        uint32_t _line_map_row_of(const _line_map_t &map, uint32_t line);        // the first visual row of the line; the total for a line past the end
        // The logical line a visual row is on, and which of that line's rows it is. A row past
        // the end answers with the last line - what makes a drag below the view keep selecting.
        uint32_t _line_map_line_at(const _line_map_t &map, uint32_t row, uint32_t *row_in_line);
        // The journal's shape: `removed` lines from `line` replaced by `inserted` ones. The lines
        // the edit wrote - the one it began on and every line it inserted - go back to one row
        // each, which is what a line nothing has laid out is worth; the view corrects the visible
        // ones from their paragraphs in the same frame.
        //
        // **It does not rebuild the tree, and the caller must.** A line-count change invalidates
        // the whole tree, and rebuilding is a pass over every line - so a splice that did it
        // itself costs that pass *per record*, and one edit is one record per caret. Sixty-four
        // carets pressing Enter in a million-line file rebuilt it sixty-four times: 236 ms,
        // measured. `_line_map_rebuild` after the batch is one pass whatever the batch held, and
        // it is free when nothing shifted, since a splice with `removed == inserted` keeps the
        // tree exact as it goes - which is every ordinary keystroke.
        //
        // **A refused room**: the splice answers false with the map as it was, and the caller builds the
        // map again rather than splicing the next record into it; the reset and the rebuild answer false with the map
        // empty, every lookup answering it as no lines.
        bool _line_map_splice(_line_map_t *map, uint32_t line, uint32_t removed, uint32_t inserted);
        bool _line_map_rebuild(_line_map_t *map); // the tree from the array, if a splice left it stale

        // ---- the view -------------------------------------------------------------------------
        //
        // What one view keeps between frames, in the state store under its own id and gone when
        // the view is: the laid-out lines, the line map over them, and the little that a gesture
        // and a blink need. Nothing about the document is here - that is the caller's struct -
        // and nothing the core already answers is either.
        // One occurrence of the query, as a byte range: the same shape a decoration has, and moved
        // the same way - `map_range` through the journal, which drops one an edit cut in half.
        struct _code_match_t
        {
            uint32_t begin, end;
        };

        // The find strip and what it found, per view. The list is built by one pass over the
        // buffer, spread across frames by `ui::FIND_BUDGET_BYTES`, and kept up to date by the
        // journal rather than rebuilt: only the lines an edit wrote are searched again.
        // The other occurrences of the word the caret is in. A second match list, and deliberately
        // **not** the find strip's - two differences, and both of them are the point.
        //
        // Its query is *derived from the caret*, so it is recomputed whenever the word or the
        // buffer moves rather than mapped forward through the journal: an edit that leaves the
        // word alone is the only case mapping could have served, and a walk is what that case is
        // worth. And it covers **the visible lines and nothing else**, because a wash is a
        // decoration: nothing counts it, nothing walks it, and an occurrence off screen changes
        // no pixel. That is what keeps it the viewport's cost like everything else here, where
        // find - which reports "1 of 27" and walks to a match - has to read the whole document
        // and is spread over frames for it.
        //
        // **A cache, so the entry's through a pointer and never in its compared bytes**:
        // its key - the caret's word, the buffer's version, the window's lines - is
        // derived, and what the next frame reads of it is the wash, which is paint. Every move of
        // that key today moves something the settle reads beside it (the caret's version, the
        // solved tree), so by value it asked for no frame of its own - until the next change that
        // makes it move with a walk or a clock, which is the bracket pair's story again.
        struct _code_occurrences_t
        {
            list_t<_code_match_t> matches;
            char word[128];      // the word the list is for; empty = nothing is highlighted
            uint64_t version;    // the buffer version it was built at
            uint32_t begin, end; // and the byte range it covers: the visible lines, with a margin
        };

        // **The walk's answer is derived** - from the query, the toggles and the buffer - so it is
        // the entry's through a pointer and never in its compared bytes: a
        // walk that moved `scanned` or grew its list in a frame would otherwise ask for the next
        // through the store, and walk itself to the end of a large file in frames nobody asked
        // for. What a frame of it draws, it draws in that frame; what asks for the next is the
        // view, for a walk short of what it draws (`_code_find_ask`).
        // What the find widget asked for, run at the top of the view's next frame: the widget is declared after the
        // text so it paints over it, and an action that moves the caret or edits must land before the map, the extent and
        // the reveal are worked out - a menu's Find Next takes the same road (`run_code_command`).
        enum class _code_find_action_t : uint32_t
        {
            none = 0,
            next,
            previous,
            replace,
            replace_all,
            close,
        };

        // **The widget's own record** (F2), the walk's beside it and as far from the compared bytes: what its keys and
        // buttons asked for, where typing follows from, and F3's search with the strip shut.
        struct _code_find_widget_state_t
        {
            _code_find_action_t actions[16]; // in the order asked; a frame's key repeats past these are dropped, never run late
            uint32_t action_count;
            // **Typing follows from an origin**: the start of what was selected, or of the word the caret was in,
            // when the strip opened - or when the person put the caret somewhere since. Each change of the query or its
            // toggles selects the first match at or after it, once the walk has reached it; none past it wraps to the
            // first, and none at all leaves the caret.
            bool opened;    // the strip was open at the last top: what tells an opening from an open strip
            bool following; // the widget changed the question - typed, a toggle pressed - and its match is not selected yet
            uint32_t origin;
            uint64_t origin_placed; // the carets' placed version the origin was read at: moved since, by the person, and it is read again
            // **F3 with the strip shut**: the file searched from the caret by `buffer_find`, a budget a frame,
            // wrapping once - never the walk's list, which covers what is drawn. Dropped by an edit, a caret placed, a
            // changed question or the strip opening: each is the person moving on.
            bool seeking;
            bool seek_begun; // it began this frame, its first budget spent there: the top's step waits for the next frame
            bool seek_forward;
            bool seek_wrapped;
            // A pattern's seek (`side_scratch`): a search paused between frames, and backward the last match it has found.
            bool seek_searching;
            bool seek_any;
            uint32_t seek_at;
            uint32_t seek_begin, seek_end;
            uint32_t seek_from, seek_to; // the begins still to search, [from, to): forward from `from`, backward down to it
            uint32_t seek_origin;        // where it began: the wrapped pass ends there
            uint64_t seek_version;       // the buffer's version it is searching
            uint64_t seek_placed;        // ... and the carets' placed version
            uint64_t seek_key;           // ... and the question
            // The place the seek stops at, index + 1 (0 = none), where nothing nearer is found: its offset bounds the
            // begins searched, and `seek_place_wrapped` says it is past the wrap - the first leg is searched whole.
            uint32_t seek_place;
            uint32_t seek_place_offset;
            bool seek_place_wrapped;
            // **The place a step stopped at** (`code_editor_event_t::find_place`), index + 1, kept while the question and
            // the carets are as they were then: the next step goes on from it, never from the unmoved caret, so a place the
            // app could not show is stepped past rather than answered again.
            uint32_t place_reached;
            uint32_t place_offset;
            uint64_t place_placed; // the carets' placed version at the stop
            uint64_t place_key;    // ... and the question
            char said_count[32];   // the count the strip showed last ("3 of 12+"), for a case
            // **The room above line 1**: points the content holds above the text while the widget is open - its
            // height and a margin - so the first lines can be scrolled out from under it. Changed at once, never eased, at
            // an opening, a closing and the replace row shown or hidden, with the container's offset moved by the same
            // amount, so the text stands where it stood; a closing floors it at 0, and only text scrolled into the room
            // moves then.
            float32_t room;
            float32_t room_shown; // ... and how much of it is scrolled into: what the view's line-and-fraction record cannot say
            uint64_t widget_id;   // the widget's element, as it was last declared: what the room and the reveal measure
        };

        struct _code_find_walk_t
        {
            list_t<_code_match_t> matches;
            uint64_t built_key; // the query and the toggles the list was built for
            uint64_t watermark; // the buffer version it was mapped to
            uint32_t scanned;   // bytes of the buffer walked so far; the whole length once complete
            bool complete;      // the walk reached the end: the count is exact
            bool overflowed;    // it stopped at ui::MAXIMUM_FIND_MATCHES
            _code_find_widget_state_t widget;
            // **The query compiled** while `code_find_t::regex` (`_code_find_regex`), with the scratch its searches run
            // in, for `regex_key` - the query, case and whole word it was compiled from. Freed with the walk.
            pyco::text::regex_t regex;
            pyco::text::regex_scratch_t scratch;      // the walk's search, paused between frames while `searching`
            pyco::text::regex_scratch_t side_scratch; // F3's seek and replace's searches: never the walk's, which a paused search holds
            bool searching;                           // a search of the walk's is paused in `scratch`
            uint64_t frame_steps;                     // the VM steps the walk spent in its last frame: at most FIND_BUDGET_STEPS and a code point's work
            uint64_t regex_key;
            bool regex_refused; // the compile refused the query: nothing is found, and `notice` says why
            // What the strip says in place of the count, for a person: a refused query's words, or why replace all
            // wrote nothing. Empty when there is nothing to say; cleared when the question changes.
            char notice[160];
        };

        // The pair around the caret, kept between frames: the walk is bounded but it is a walk, and
        // nothing about its answer changes until the carets or the text do (the set's version and the buffer's)
        // or the highlighter reaches lines it had not (its frontier). **A cache, so the entry's
        // through a pointer and never in its compared bytes**: keyed on the
        // frontier, it moved in every frame the lexer did and asked for the next through the
        // store, so the lexer's own asking was never the road to its frames - and what the next
        // frame reads of it is the boxes, which are paint.
        struct _code_brackets_t
        {
            allocator_t *allocator; // the one it was made with, which it keeps
            uint64_t version;       // the buffer version it was walked at
            uint64_t carets;        // ... and the set's: the pair is the one around its primary caret
            uint32_t frontier;      // ... and the highlighter's reach
            uint64_t layer;         // ... and the syntax layer's version, where the brackets are its
            uint64_t serial;        // ... and the analysis's generation: a layer of another provider at the same version is another layer
            uint32_t bound;         // ... and the token bound, which a long line's brackets are read to
            uint32_t open, close;   // the offsets of the two bracket characters
            bool found, known;
        };

        // The completion popup, per view. `prefix_begin` is a byte of the buffer and not a length,
        // because what closes the popup is the caret going *behind where the word started* - a
        // rule that has to survive the word growing and shrinking under it. `typed_run` is the
        // trigger nobody presses: two identifier characters in a row open the list, so completion
        // arrives without a chord and without opening on every single letter.
        struct _code_completion_t
        {
            bool open;  // wanted: there is a word to complete, whether or not anything matches it yet
            bool shown; // the layer was opened for it; one the core has closed since is not wanted any more
            // The word the list is about, fixed the frame it opens and not refreshed: `prefix_begin`
            // is where that word starts and `line` is the line it is on. The list is over when the
            // caret goes behind the one or leaves the other - a newline, an arrow, a press - or a
            // list wanted for a word that had nothing to offer would come back on the next line
            // with everything in it.
            bool anchored;
            uint32_t prefix_begin;
            uint32_t line;
            int32_t highlight; // the row the keyboard is on - 0 the frame the list opens, so Tab and Enter take the first row as in every editor; never focus, since the layer takes none
            int32_t revealed;  // the highlight the list was last scrolled to, so a wheel is left alone
            uint32_t typed_run;
            uint32_t count; // the rows it had last frame: what Enter and Tab ask before this frame's list exists
            // The chosen row's commit characters last frame (B7), zero-terminated: what `_typing` asks before this
            // frame's list exists, as Enter and Tab ask `count`. Empty while no row is chosen.
            char commit[COMPLETION_COMMIT_BYTES + 1];
        };

        // The hover tooltip: what it is about, and how long the pointer has been there. The dwell
        // is measured against the **word**, not against the item - `item_t::hover_time` is "hot
        // without a break" and a pointer sliding along a line never breaks it, so it would reach
        // the delay for a word it has only just arrived at.
        struct _code_hover_t
        {
            bool open;
            bool from_caret;       // the command asked for it rather than a pointer: anchored at the caret, until the caret leaves its word or the document is edited
            uint64_t from_version; // ... the buffer's version when it was asked for: an edit since ends it (B8)
            uint32_t word_begin, word_end;
            float64_t since;
            bool dwelling;
            // **The word the popup shows, which may be entered** (B8). `word_begin`/`word_end` above are the word the
            // dwell is on; the popup stays on the word it showed while the pointer is inside it, and for
            // CODE_HOVER_LEAVE_SECONDS after it left for anywhere else (`left_at`, 0 while on the word or inside) - the
            // way into it crosses the gap and the line under the word - and moves to another word only when that one's
            // dwell is reached. `shown_box` is the shown word's rectangle, the anchor a kept popup stays at. `seen`:
            // the layer was open last frame, so one closed by the core since - Escape, a press outside - is told from
            // one this code closed. `dismissed`: closed so (or by a press in the view), and not opened again until the
            // pointer leaves the shown word.
            uint32_t shown_begin, shown_end;
            rectangle_t shown_box;
            float64_t left_at;
            bool seen;
            bool dismissed;
        };

        // The word under a Command-held pointer, and whether the provider has a definition for
        // it. Kept because the answer is a provider call and the pointer moves every frame; the
        // key is what says it is still the same question. **The answer is a cache, behind a
        // pointer the entry owns**: derived, and only what the rows
        // underline is state - the next frame's press reads it. **A cache key names everything
        // the value is derived from**: the word, the buffer's version and the
        // version the question was asked in, which a provider set in place of another puts back to
        // 0 - keyed on the word and the text alone, a word held before the analysis landed was
        // answered "nowhere" until it moved.
        struct _code_link_answer_t
        {
            allocator_t *allocator; // the one it was made with, which it keeps
            uint32_t begin, end;
            uint64_t version;      // the buffer's
            uint64_t acknowledged; // the analysis's: the version the question was asked in
            uint64_t serial;       // ... and its generation: another provider, or a publish since, is another question
            bool answered;         // the provider has somewhere to go
            bool known;            // ... and it has been asked
        };
        struct _code_link_t
        {
            _code_link_answer_t *answer;     // made with the entry, freed by its release hook
            uint32_t drawn_begin, drawn_end; // what the rows actually underline, in the buffer's bytes (the rows add the preedit): empty unless the provider answered
        };

        // ---- sections ----------------------------------------------------------------------
        //
        // One of the app's sections, placed: the line it hangs on, how many rows it takes and
        // where those rows sit inside that line's block. Resolved once a frame in `_resolve`
        // into the frame's arena, because an anchor has to be asked and a height has to be
        // rounded, and every step below reads the answer rather than working it out again.
        struct _code_section_placed_t
        {
            uint32_t line;
            uint32_t index; // into options.sections
            uint32_t rows;  // its height, in rows
            uint32_t row;   // its first row within the line's block
            code_section_side_t side;
        };
        // The same table by line, which is what the arithmetic asks: a line's rows are
        // `above + text + below` and everything that turns a line into a y needs the split. Sorted
        // by line and binary-searched - an app declares a handful of sections, and a walk per row
        // would be the one thing here that is not the viewport's cost.
        struct _code_section_line_t
        {
            uint32_t line;
            uint32_t above, below; // rows
        };

        // What the last solve laid the view out with: what `code_offset_rectangle`
        // and `code_visible_lines` answer from between frames, as the grid answers from its stored
        // layout. Written by every solve; `solved` false until the first.
        struct _code_geometry_t
        {
            bool solved;
            uint64_t version;               // the buffer version the solve laid the lines out at: a text edited since answers nothing
            float32_t scale, row_points;    //
            float32_t text_left;            // points from the content's left edge to the first glyph
            bool wraps;                     // and at what, as `_code_line` lays a line out
            float32_t wrap_pixels;          //
            uint32_t wrap_columns;          // ... and in columns, what a long line's estimate is of
            pyco::text::text_style_t style; //
            pyco::text::context_t text;     //
            scroll_offset_t offset;         // where the container stood: the content's points less this are the element's
            float32_t viewport_height;      // points of content it showed: the rows on screen a range's rectangles are answered for (B9)
            uint32_t first_line, last_line; // the lines at its top and bottom rows
        };

        struct _code_view_state_t; // below: the frame names it, and the state keeps the frame's record

        // One token layer as a frame reads it: the provider's spans where they lie, in the bytes of
        // the version they were published for, and the bridge from that version to now. `count` 0
        // is a layer with nothing to draw: none published, or published for a version no longer held.
        struct _code_layer_read_t
        {
            const pyco::text::token_span_t *spans;
            uint32_t count;
            pyco::text::bridge_t bridge;
            uint64_t version; // the version the spans were published for
        };

        // The buffer's bytes under the pointer: one cluster, the line it is on and the paragraph
        // line (the visual row inside that line) it is drawn on. `found` false is "nothing under
        // it" - the gutter, a section, past the last row, after a line's end, the preedit.
        struct _code_byte_t
        {
            uint32_t line, begin, end, row;
            bool found;
        };

        // What one call resolves once and every step below reads. The row height, the gutter's
        // width and the wrap width are arithmetic from the face - never a size measured back from
        // the solve, which is a frame old - and only the scroll offset and the viewport are last
        // frame's, because neither means anything until the element has been laid out once.
        struct _code_frame_t
        {
            builder_t builder;
            code_document_t *document;
            code_view_t *view; // the app's: the carets, the scroll, the find strip and the toggles a person made
            _code_view_state_t *state;
            // By value, and the markers copied with it: the callback runs inside the solve, long
            // after `code_editor` returned, so a pointer to the caller's options - which are
            // usually a temporary written at the call - would be reading a dead stack frame.
            code_editor_options_t options;
            const theme_t *tokens;
            pyco::text::context_t text;
            pyco::text::text_style_t style;
            float32_t scale;
            float32_t row_pixels, row_points; // one height for every row: a monospace editor has no reason to vary it
            float32_t digit_pixels;           // one digit's advance: what the gutter's width is arithmetic over
            float32_t gutter_points;          // 0 with no gutter
            float32_t minimap_points;         // 0 with no minimap: the strip's width
            float32_t minimap_reserved;       // ... and how much of it is taken out of the text: the same, or 0 while it floats
            float32_t minimap_opacity;        // 1 = opaque and reserved; below it the strip floats over the code at this alpha
            float32_t scrollbar_points;       // what the core's vertical track takes, reserved whether or not a thumb is showing
            float32_t minimap_line;           // points a line takes in the strip, clamped to the row height
            float32_t minimap_column;         // points a character takes
            float32_t text_left;              // points from the content's left edge to the first glyph
            bool wraps;                       // the lines wrap this frame, at `wrap_pixels`: `wrap` is on and the view was solved last frame to say how wide - the frame a view first appears in has no width yet, and lays its lines out unwrapped
            float32_t wrap_pixels;            // ... which is the viewport's width less what stands in it - and **may be nothing: a width that ran out is a width**, at which the lines wrap as they do at a pixel, never "they do not wrap"
            uint32_t line_count;
            uint32_t caret_line; // the primary caret's line: the current-line wash
            // The pointer placed or dragged the caret this frame: it is where the pointer is, which
            // is in view by construction, so the reveal keeps no margin around it - a press near
            // the edge must not scroll, and a drag past the edge scrolls by exactly what it went past.
            bool pointer_caret;
            // A text drag is held over the view: the byte its text would go to, drawn as the caret
            // in place of every caret of the view's own.
            bool drop_shown;
            uint32_t drop_offset;
            paint_t text_paint;
            float64_t now;
            uint64_t id;
            bool focused, disabled, read_only, wrap, whitespace, folding;
            // The pair the caret is inside, found once per frame and drawn by the two rows that
            // hold it. `bracket_close` is the partner, wherever it is; both are the offsets of
            // the bracket characters themselves.
            uint32_t bracket_open, bracket_close;
            bool bracket_found;
            // The provider's token layers, read once a frame where they lie; each row places the spans
            // that reach it, and the minimap the same.
            _code_layer_read_t layers[(uint32_t)pyco::text::token_layer_t::count];
            bool layered; // any layer has spans to place
            // The app's sections, placed, in the frame's arena. `lines` is the same set folded by
            // line for the row arithmetic; both are sorted by line.
            const _code_section_placed_t *sections;
            uint32_t section_count;
            const _code_section_line_t *section_lines;
            uint32_t section_line_count;
            uint64_t section_hash;
            bool diagnostics; // the document has some and the options draw them
            // The last jump the view made, reported back through the event; a definition in another
            // file has its path copied into the frame's arena, which is exactly as long as the
            // caller needs it. And Back or Forward asked with nothing left in the view's stack.
            bool jumped;
            code_jump_t jump;
            code_navigate_past_t navigate_past;
            bool center_caret;       // the reveal puts the caret in the middle rather than just inside the edge: where a jump lands
            uint32_t app_command;    // an app's key pressed this frame (`code_command_t::app`), for the event; 0 = none
            bool find_reveal;        // find put the caret on a match - Enter, a button, typing's follow: the reveal keeps it clear of the widget
            uint32_t find_toggled;   // the app's find toggles pressed this frame, a bit each, for the event
            uint32_t find_place;     // a step stopped at a place this frame: its index + 1, for the event; 0 = none
            bool find_place_forward; // ... and which way it went
            // How many rows the completion popup had last frame, and whether a key accepted one.
            // The count is what Enter and Tab need before the list is built: they are the popup's
            // only while there is a row to take, or a view with one open would stop taking
            // newlines and indents.
            uint32_t completion_count;
            bool completion_accept;
            // A commit character typed while a row was chosen (B7): not typed by `_typing` but held here, so the popup
            // accepts the row first and the text is typed after it. `completion_commit` is its first byte, 0 = none.
            const char *completion_typed;
            char completion_commit;
            edit_outcome_t outcome; // what an accepted row did, for the event
            // The word a Command-held pointer is over *and* the provider has a definition for:
            // an underline that promises a jump the click can actually make. Empty when there is
            // none, which is also what a provider with a null `definition` always answers.
            uint32_t link_begin, link_end;
            // What the pointer is over in this frame's text, asked once after the frame's edits
            // and the map are settled: the hover and the underline are both about it, and it is
            // the view's half of "the offset under the pointer" an app will be able to read.
            _code_byte_t pointer_byte;
        };

        // **The questions that answer with edits** (B4): a format asked, a rename's field and its question, and the
        // code actions' menu - each asked every frame with the arguments it was first asked with, in bytes of the version
        // acknowledged then, until it answers or CODE_QUESTION_SECONDS pass.
        struct _code_questions_t
        {
            bool formatting;
            float64_t format_at; // when it was asked: the time it is timed out from
            uint64_t format_version;
            uint32_t format_begin, format_end;
            // The rename: its range asked (`ranging`), then the field over the symbol, then its edits asked (`renaming`).
            bool rename_open;
            bool ranging, renaming;
            bool rename_focus; // the field takes the keyboard the frame it appears
            bool rename_shown; // its layer was opened: one the core has closed since is the rename left
            float64_t rename_at;
            uint64_t rename_version;
            uint32_t rename_offset;            // where it was asked, a byte of `rename_version`
            uint64_t symbol_version;           // the version the symbol's range was answered in ...
            uint32_t symbol_begin, symbol_end; // ... and its bytes there
            char name[RENAME_NAME_BYTES + 1];  // the field's text: the symbol's name, then the person's
            // The code actions' menu.
            bool actions_open;
            bool actions_shown;
            float64_t actions_at;
            uint64_t actions_version;
            uint32_t actions_begin, actions_end;
        };

        struct _code_view_state_t
        {
            _code_find_walk_t *find_walk; // made with the entry, freed by its release hook: the strip's matches, derived from the view's query
            // **The record the frame's rows read**: `code_editor` resolves it there and `_declare_rows` reads it
            // inside `end`, after the call has returned - a block of the view's own, had with its state and kept, so
            // nothing is allocated for it at rest. Overwritten every frame; read by that frame alone. A pointer, never the
            // record itself: what rides in the store must not change at rest, or the store asks a frame every frame.
            _code_frame_t *record;
            // **The options' arrays, kept for that record**: the caller's may be gone by the time the rows are
            // declared, so each frame's are copied here, into lists reused frame to frame - only a growth can be refused.
            list_t<code_marker_t> markers;
            list_t<code_source_t> change_sources, style_sources;
            list_t<code_remote_caret_t> remote_carets;
            list_t<code_gutter_lane_t> lanes;
            list_t<code_line_wash_t> washes;
            list_t<code_section_t> declared_sections;
            list_t<uint32_t> pinned_heads;
            list_t<bool> pinned_quiet; // the pinned heads' `quiet`, copied with them
            list_t<code_fold_head_t> fold_heads;
            // The pinned band's size as the last solve drew it (`code_pinned_t`), points from the view's top left: {} where
            // none was. What a press over the view's top asks, which comes before this frame's solve as a section's does.
            vector2_t pinned_drawn;
            // **Which view this was built for** (`code_view_t::_serial`): a view freed and a new one
            // declared under its id in the same frame finds an entry that is not its own, and starts
            // afresh - its caches rebuilt and the container put where the new view says.
            uint64_t serial;
            // Where the view last put its container, points: the container somewhere else at the
            // next frame was moved by something that is not the view - the wheel, a thumb, a reveal,
            // an eased leg - and the view takes its place from it; where it was left, the view puts
            // it back where its own line and place say, through whatever the edits, a zoom or a
            // wrap did to the rows above.
            scroll_offset_t pushed;
            _code_occurrences_t *occurrences; // made with the entry, freed by its release hook
            _code_row_starts_t *row_starts;   // ... and the long lines' row starts it found, behind a pointer as the line cache is
            _code_wraps_t *wraps;             // ... and the wrapped rows of the long lines it has seen
            // The laid-out lines, **behind a pointer the entry owns**: the
            // cache's clock moves every frame and the store compares the entry's own bytes, so kept
            // by value a code view never let its context rest. What a frame reads of the text is
            // the document's version, which this state keeps beside it.
            pyco::text::line_cache_t *lines;
            _line_map_t map;
            uint64_t buffer_watermark; // the buffer version the map was spliced to
            uint64_t fold_version;     // the document's fold set the map's hidden lines came from
            uint32_t map_columns;      // the columns the map counts a long line's wrapped rows at: 0, its byte-rows, where the view did not wrap when it was built
            // The section rows this view has **applied to the map**, and nothing else knows: the
            // map stores one total per line, so recovering a line's text rows when its sections
            // change needs what they were. Compared by hash, so an unchanged handful of sections
            // costs one number per frame and no walk.
            list_t<_code_section_line_t> sections;
            uint64_t section_hash;
            // Where the minimap's box was grabbed, points from its top: a handle picked up where
            // it was grabbed does not snap under the pointer, which is `sliders.cpp`'s rule and
            // the one thing a minimap's drag keeps from a slider's.
            float32_t minimap_grab;
            uint64_t caret_version; // the set's placed version the caret was last revealed at (carets_placed_version)
            // **The caret's column, kept and moved**: the clusters from the line's
            // start to `column_anchor` - a cluster's start a bounded distance behind the caret - at the buffer's
            // `column_version`. The next frame counts from the anchor to wherever the caret is, and
            // carries it through the edits since only where none touched the line from its start to
            // the anchor: a cost of the distance moved, never of the line.
            bool column_known;
            uint64_t column_version;
            uint32_t column_line_begin, column_anchor, column_before_anchor;
            float64_t blink_at;       // when it last moved: the blink's phase origin
            float32_t widest;         // points: the widest line laid out so far, which is what there is to scroll across
            uint32_t press_offset;    // the byte a press landed on: a dragged selection's anchor
            uint32_t drag_kind;       // 0 bytes, 1 words, 2 lines, 3 a column of carets
            vector2_t press_content;  // where the press was in the content, points: what a column drag spans
            uint32_t fold_request;    // a fold marker was clicked in the solve: the line plus one, applied next frame
            bool fold_request_folded; //  ... to this
            // A number an app acts on (`numbers_interactive`), pressed: its line plus one while the press has not yet
            // travelled the drag threshold - nothing selected - and whether it has since, selecting by lines. Released
            // before it has, the line is the frame's click, carried to the gutter's report (`number_clicked`).
            uint32_t number_press;
            bool number_dragged;
            uint32_t number_clicked;
            // The gutter zone under the pointer, from this frame's resolve (`_gutter_report`): its lane's place in the
            // layout plus one and its line plus one, 0 for none - what underlines a hovered number or lane's words - and
            // the pointer in the view's points, which says whether it is over a lane's standing words.
            uint32_t gutter_hover_lane, gutter_hover_line;
            vector2_t pointer_points;

            bool dragging;
            _code_brackets_t *brackets; // made with the entry, freed by its release hook
            _code_completion_t completion;
            _code_questions_t questions;
            _code_hover_t hover;
            _code_link_t link;
            bool signature_open; // the signature popup; what it says is asked again every frame the caret or the text moves
            bool signature_seen; // its layer was open last frame: one the core closed since (Escape, a press outside) ends it
            _code_geometry_t geometry;
            bool unmeasured_said; // a frame whose face measured no row or no digit was said: once a spell, again after a measured frame
        };

        // view.cpp: the line as it is drawn - the buffer's bytes with the preedit spliced in -
        // laid out through the cache for a line the highlighter has reached, and into the frame's
        // temporary arena for one that is still beyond its frontier. A line drawn plain because
        // the frontier has not arrived must not be *cached* plain: its entry would still be there
        // when the frontier passes it, and the tokens are keyed on the buffer's version, which
        // has not moved.
        const pyco::text::paragraph_t *_code_line(_code_frame_t *frame, uint32_t line, string_t *text = nullptr); // `text`: what it was laid out from, for a hit test

        // view.cpp: **the rows a line is drawn as**. A line longer than CODE_ROW_BYTES
        // is cut into its byte-rows (rows.cpp), each laid out alone through the cache's `cached_row` -
        // wrapped on its own where the view wraps, its visual rows then kept in the line's
        // tree (wraps.cpp). A line no longer is one byte-row, the whole line, laid out by `_code_line`
        // as it always was - wrapped or not - so every short line draws, hits and places as before.
        // **A row or a cell measured**: above 0 and finite. A face that measures nothing - its making refused, a size of 0,
        // a size not finite - measures 0 or NaN, and every per-row and per-cell sum after it would divide by that: the code
        // view and the code block draw nothing that frame instead, said. Never a clamp to a made-up height.
        bool _code_measured(float32_t points);
        uint32_t _code_wrap_columns(const _code_frame_t &frame);                                                                    // the columns the view wraps at: 0 where it does not
        uint32_t _code_line_rows(const _code_frame_t &frame, uint32_t line);                                                        // the byte-rows the line is drawn as
        _code_row_t _code_view_row(const _code_frame_t &frame, uint32_t line, uint32_t row);                                        // ... one of them
        uint32_t _code_view_row_at(const _code_frame_t &frame, uint32_t line, uint32_t offset);                                     // ... the one an offset of the line is drawn in
        const pyco::text::paragraph_t *_code_row_paragraph(_code_frame_t *frame, const _code_row_t &row, string_t *text = nullptr); // the row laid out: the line's own paragraph for a whole one; a long wrapped line's tree set from it
        // A line's **visual** rows by its byte-rows: one a byte-row where the view does not wrap; a short
        // wrapped line's its paragraph's, all in its one byte-row; a long wrapped line's its tree's - its
        // estimate where the view has no tree for it.
        uint32_t _code_visual_before(const _code_frame_t &frame, uint32_t line, uint32_t row);                 // the visual rows of the byte-rows before `row`
        uint32_t _code_visual_rows(const _code_frame_t &frame, uint32_t line, uint32_t row);                   // ... of byte-row `row` (a short wrapped line: 0, the map's)
        uint32_t _code_visual_total(const _code_frame_t &frame, uint32_t line);                                // a long line's, all of them
        uint32_t _code_visual_find(const _code_frame_t &frame, uint32_t line, uint32_t visual, uint32_t *sub); // the byte-row holding the line's text row `visual`, and the row inside it

        // document.cpp: the private table, made on first use by a door that can say no. Every door
        // that makes it goes through it, which is what makes `code_document_t{}` a usable document.
        // **Null where its room is refused**: said, and nothing of the document made -
        // no table, no language, no editor, no highlighter - so the door answers its refusal with the
        // document as it was, and the next door with room makes it. A reader never makes it: on a
        // null table it answers that there is nothing; a read that follows a door that made it asserts
        // it (`_code_state`).
        _code_document_t *_code_ensure(code_document_t *document, allocator_t *allocator);
        // The table a door before this one made: stopped in every build where it was not - never a read through null.
        inline _code_document_t *_code_state(const code_document_t &document)
        {
            PYCO_ASSERT(document._state != nullptr);
            if (!document._state)
            {
                PYCO_TRAP(); // a read the door before it should have made: a handler that returned, or asserts turned off, do not reach it
            }
            return document._state;
        }
        // The lazy mapping every entry point does first. `synchronise_code` is this over a pointer;
        // the tables it moves are reached through `_state`, which is a mutable pointer whether the
        // document is held by value or by reference - so a reader needs no cast to bring them up.
        void _code_sync(const code_document_t &document);
        // document.cpp: the line something the app placed is on **now**. Every per-line thing an
        // app hands the view - a marker, a change, a wash, a section - names its place the same
        // way, as a line or as an anchor that follows the text, and the rule for reading it is
        // one rule: the anchor's line when there is one, `line` otherwise, and false once the
        // anchor's text is gone - never placed on whatever line happens to have that number
        // now, which is the same answer a provider's diagnostic gives. Four copies of it were
        // four places for the "gone" half to be forgotten.
        bool _code_placed_line(const code_document_t &document, uint32_t line, code_anchor_t anchor, uint32_t *out);

        // view.cpp: one visual row's height in points, resolved the way the view resolves it - from
        // the monospace face and the scope's size, never measured back from a solve. What the field
        // host is as tall as, so its rows and the view's are the same rows.
        float32_t _code_row_height(builder_t builder);

        // view.cpp: the width of the gutter's marker column, which is the one zone of it that is
        // the *app's* - a breakpoint of its own, and the provider's worst mark on the line. The
        // width, the drawing and the press all ask here, or a mark is drawn beside the column it
        // was reserved and a press lands in a zone nothing draws. Everything right of it is the
        // line numbers, and a press there selects the line.
        constexpr float32_t CODE_GUTTER_PADDING = 8.0f;      // points either side of the gutter's content: the width, the marks and the press all measure from it
        constexpr float32_t CODE_CHANGE_BAR_WIDTH = 3.0f;    // points of the change bar's lane
        constexpr float32_t CODE_FIND_SCOPE_OPACITY = 0.35f; // find in selection's range: a share of a match's color, quieter than any match
        constexpr float32_t CODE_LANE_TEXT_PADDING = 4.0f;   // points either side of a lane's text: a column of names hard against the column beside it reads as one word run into another, and the inset is the view's like the rest of the layout
        constexpr uint32_t MAXIMUM_GUTTER_LANES = 16;        // the view's four plus what an app may add: a bound, so the layout is a stack array
        // Another's caret: its tag's text at this much of the view's size, inset by
        // the padding either side, on its paint; its selections washed at this opacity of its paint.
        constexpr float32_t CODE_REMOTE_TAG_TEXT = 0.75f;
        constexpr float32_t CODE_REMOTE_TAG_PADDING = 3.0f; // points
        constexpr float32_t CODE_REMOTE_SELECTION_OPACITY = 0.3f;
        bool _code_remote_drawn(const _code_frame_t &frame, const code_remote_caret_t &other); // draw.cpp: another's set this view can draw - attached, not its own, with a paint

        // draw.cpp: the syntax group's color, by kind. Shared because the minimap paints the same
        // kinds in the same colors and a second copy would drift - a strip whose colors disagree
        // with the code beside it is worse than one with no color at all. A kind the theme does
        // not name answers `{}`, which the rows read as the text paint.
        color_t _code_token_color(const theme_t &tokens, pyco::text::token_kind_t kind);
        // draw.cpp: and a diagnostic's, shared for the same reason - a squiggle, the gutter's mark
        // and the strip's mark are three pictures of one severity and must never disagree about
        // which it is.
        color_t _code_severity_color(const theme_t &tokens, pyco::text::severity_t severity);

        // One walk decides where every column of the gutter is, and the width, the drawing and
        // the press zones all read it. They used to each measure the columns for themselves and
        // that is precisely how a provider's mark came out half in the padding beside the column
        // reserved for it, so there is one answer here and nowhere else.
        //
        //   PADDING | markers | [leading lanes] | numbers | folds | [trailing lanes] | change | PADDING | [text lanes]
        enum class _gutter_lane_kind_t : uint32_t
        {
            markers = 0,
            numbers,
            change,
            folds,
            app,
        };
        struct _gutter_lane_t
        {
            _gutter_lane_kind_t kind;
            float32_t x, width; // points, from the gutter's own leading edge
            uint32_t index;     // `app`: which of options.lanes
        };
        struct _gutter_layout_t
        {
            _gutter_lane_t lanes[MAXIMUM_GUTTER_LANES];
            uint32_t count;
            float32_t width; // the gutter's whole
        };
        struct _code_frame_t;
        float32_t _code_marker_column(const _code_frame_t &frame);
        void _gutter_layout(const _code_frame_t &frame, const code_editor_options_t &options, _gutter_layout_t *layout);
        // The lane an x inside the gutter is in, or null: what a press and a cursor ask.
        const _gutter_lane_t *_gutter_lane_at(const _gutter_layout_t &layout, float32_t x);
        // The view's own lane of a kind, or null when the options left it out: where the numbers
        // are for a press, where the fold chevron goes for its item. Asked of the layout, never
        // worked out again beside it.
        const _gutter_lane_t *_gutter_lane_of(const _gutter_layout_t &layout, _gutter_lane_kind_t kind);

        // minimap.cpp: the strip down the view's far edge. One answer for where
        // the window sits and how it maps to the document, read by the draw, the viewport box, the
        // press and the drag - the gutter's lesson, where three places measuring the columns each
        // for themselves is how a mark came out beside the column reserved for it.
        //
        // Its unit is the **line**: a wrapped line's continuation rows would need the laid-out
        // paragraph, which exists only for the lines the viewport shows. Folds are skipped by
        // construction, because the window is filled by stepping *rows* - a hidden line has none.
        // A long line the view cuts into byte-rows is a strip row a byte-row:
        // where each begins is known without laying anything out.
        //
        // **The window's top is one continuous number**: the strip position of the view's own first row
        // and its fraction, less the box's top in lines - the strip row the view's top is in drawn with that fraction at
        // the box's top exactly, and the rows above it at whole lines up from there. The first row of the window is then
        // cut by `offset`, in (-line, 0], snapped to a device pixel once for the whole strip. Two floors of two numbers
        // that grow at different rates - the view's row and the box's lines - stepped the content back a line each time
        // the second ticked alone, which is the jitter a long file showed while it scrolled.
        struct _minimap_place_t
        {
            bool present;       // the strip is asked for and there is room for it
            rectangle_t strip;  // points, in the viewport's own space
            uint32_t first;     // the window's first line
            uint32_t first_row; // ... and its first byte-row there: 0 but inside a long line the view cuts
            float32_t offset;   // points: where the first row is drawn, in (-line, 0] - cut by the strip's top - and 0 where the file fits
            uint32_t count;     // the strip rows in it: those that reach the strip, at most `capacity` + 2 (a cut row at the top and one at the foot), or what is left of the document
            uint32_t capacity;  // the whole strip rows the strip can hold
            uint32_t last;      // the last line of the window: what the highlighter is asked for
            // The viewport's box, and **which of the two placements it is depends on whether the
            // file fits on the strip**, because the two cases want opposite orderings.
            //
            // A file that does not fit gets a scrollbar over the whole document drawn on the
            // strip, and the window is derived from where it lands. That is the one formulation a
            // drag can be written against there: a box placed on the lines it shows barely moves,
            // because a long file's window slides under it by very nearly the same amount - so
            // solving it back for a scroll is ill-conditioned exactly where a person drags
            // hardest.
            //
            // A file that fits is pinned - nothing slides - so the strip is a direct scale of the
            // document and the box is placed on the lines it shows, which there is the simple
            // statement rather than the ill-conditioned one. Placed the first way it sits over
            // blank strip below the last line while the view is showing code,
            // because the file only occupies the top of the strip.
            float32_t box_y, box_height; // points, in the strip
            float32_t travel;            // the room the box moves in: what a ratio is taken over
            float64_t scroll_base;       // the text's offset a ratio of 0 is, less the room: find's room above line 1 in a file the strip holds whole, where the box stands on the lines shown (F2)
            // The room the **container** scrolls in, points: `content_height - viewport`, which is
            // what the core's own thumb is a ratio of. It is not the document's rows less the
            // viewport's: with `no_scroll_past_end` off the content is a page taller than the
            // file, and a strip measured against the shorter range pins at the end while the view
            // still has a page to go - the box stops and the code keeps moving, which is the one
            // thing a person reads as "the minimap is out of sync".
            float64_t scroll_span;
        };
        // Points: a view's place read back from a container's is within this of it - so a top within it of a row's top is
        // that row's top, for the view's rows and the minimap's window alike.
        constexpr float64_t CODE_SCROLL_SAME = 1.0e-3;
        // intelligence.cpp: the active parameter's bytes of a signature a provider answered, clamped to its text and to a UTF-8
        // sequence's start; false where nothing is lit.
        bool _code_signature_run(const pyco::text::signature_t &answer, uint32_t *byte_begin, uint32_t *byte_end);
        _minimap_place_t _minimap_place(const _code_frame_t &frame, const viewport_t &viewport);
        // The window drawn into the strip's own element, inside the solve beside the rows.
        void _minimap_declare(_code_frame_t *frame, builder_t builder, const _minimap_place_t &place);
        // The scrollbar's column made opaque: the editor's ground over whatever the view drew under it, under the
        // track's marks and the thumb - wherever the view reserves the column.
        void _code_scrollbar_ground_declare(_code_frame_t *frame, builder_t builder, const viewport_t &viewport);
        // The strip's marks on the core's vertical track where the view scrolls, strip or no strip: the same
        // gathering over the whole document, a mark a row of the track.
        void _code_track_declare(_code_frame_t *frame, builder_t builder, const viewport_t &viewport);
        // The press and the drag, answered at the top of the frame against the picture that was
        // drawn: the strip's item is declared inside the solve, so a result read there is a frame
        // late - exactly the gutter's zones' problem and the same answer. Writes the scroll live.
        void _minimap_press(_code_frame_t *frame, vector2_t viewport);

        // sections.cpp: the app's sections resolved into the frame's two tables, and the
        // arithmetic every walk that turns a line into a row now goes through.
        //
        // The map keeps storing **one total per line**, so everything it already answers -
        // `_line_map_row_of`, `_line_map_line_at`, the splice, the prefix sum - is untouched;
        // what these add is the split of that total into the rows above the text, the text's own
        // and the rows below. `_line_map_row_of(line)` is the first row of the line's *block*
        // and is what a section is placed at; `_code_text_row(line)` is where its text starts and
        // is what every caret, every gutter cell and every row draw must use from here on.
        void _code_sections_resolve(_code_frame_t *frame, allocator_t *arena);                   // a refused room: none placed, said and the frame marked refused
        uint32_t _code_section_rows(const _code_frame_t &frame, uint32_t line, uint32_t *above); // the rows the line's sections take; *above = the ones over its text
        uint32_t _code_text_row(const _code_frame_t &frame, uint32_t line);                      // the line's first *text* row
        // ... over a map and the section rows applied to it, for a caller with no frame: what the
        // view's questions ask between frames, with the rows the last solve left
        uint32_t _code_text_row_in(const _line_map_t &map, const _code_section_line_t *sections, uint32_t section_count, uint32_t line);
        uint32_t _code_text_rows(const _code_frame_t &frame, uint32_t line); // its rows less its sections'; 0 for a hidden line
        // A row of a line's block classified: true when it is one of the line's text rows, with
        // `text_within` the row within the paragraph; false when it is a section's, with
        // `text_within` clamped to the nearest text row - which is what makes a drag across a
        // section go on selecting the lines either side of it.
        bool _code_row_is_text(const _code_frame_t &frame, uint32_t line, uint32_t within, uint32_t *text_within);
        // The map brought into line with a section table that has changed - opened, closed,
        // resized or moved. The lines of the old table and of the new one are walked and their
        // totals rewritten; nothing else touches them, and a line's text rows are recovered as
        // `map rows - the sections that were on it`.
        void _code_sections_apply(_code_frame_t *frame);
        // The applied table spliced with the map (same shape as `_line_map_splice`), and thrown
        // away when the map is rebuilt from nothing: it is a shadow of the map's totals and is
        // only meaningful beside them.
        void _code_sections_splice(_code_view_state_t *state, uint32_t line, uint32_t removed, uint32_t inserted);
        void _code_sections_forget(_code_view_state_t *state);
        // The section boxes of the visible lines, declared inside the solve beside the rows.
        void _code_sections_declare(_code_frame_t *frame, builder_t builder, const viewport_t &viewport, uint32_t first_line, uint32_t last_line);
        // **Where the text ends on the right**: the viewport's width less the scrollbar's room, which is reserved
        // whether or not a thumb is showing, and a minimap's strip where it takes one. The one place the number is read:
        // a row's clip, a remote caret's tag, and a section's pane - which stops there, so a view nested in it draws its
        // own track beside the outer view's and never on it.
        float32_t _code_text_right(const _code_frame_t &frame, float32_t viewport_width); // view.cpp
        // `reveal_code_section`'s answer: the row a named section starts at, or false.
        bool _code_section_row_of(const _code_frame_t &frame, const char *name, uint32_t *row, uint32_t *rows);

        // view.cpp: the caret in the view's own points from its top-left, for the layers placed
        // beside the view at it (`anchor_id` the view, `at_point`) - the completion list below it,
        // the signature tooltip above it and a hover asked from the keyboard.
        rectangle_t _code_caret_local(_code_frame_t *frame);

        // completion.cpp: the popup and the four rules that drive it. Nothing here declares
        // anything until `_code_completion_popup`, which is called after the view's input and
        // before its rows - what an accept does to the text has to be in the buffer before the
        // line map is brought up to it.
        void _code_completion_typed(_code_frame_t *frame, const char *typed);                      // a trigger character, or the second identifier character of a run
        bool _code_completion_key(_code_frame_t *frame, const key_event_t &event, uint32_t count); // the chords it owns while it is open; the count is only needed for the two that accept
        void _code_completion_popup(_code_frame_t *frame, bool accept);
        bool _code_completion_commits(const _code_frame_t &frame, const char *typed); // a commit character of the row chosen last frame, typed first
        // questions.cpp (B4): the four commands asked, and each frame's asking, field and menu - declared after the
        // completion popup and before anything is measured, since an answer applied is an edit.
        void _code_question_command(_code_frame_t *frame, code_command_t command);
        void _code_questions(_code_frame_t *frame);
        bool _code_question_offered(const code_document_t &document, code_command_t command); // the provider has the command's entries
        rectangle_t _code_offset_local(_code_frame_t *frame, uint32_t offset);                // an offset's place in the view's own points, as the caret's
        void _code_completion_close(_code_view_state_t *state);
        bool _code_completion_prefix(const code_document_t &document, uint32_t caret, uint32_t *begin, uint32_t *end);

        // keymap.cpp: the view's own table, looked up after the text keymap.
        code_command_t _code_lookup(const code_keymap_t &keymap, application::key_t key, uint32_t modifiers);
        const code_binding_t *_code_binding(const code_keymap_t &keymap, application::key_t key, uint32_t modifiers); // the first row with the chord, or null

        // sources.cpp: the snapshot seam - the public calls, and these for what the
        // document and the provider reach it through.
        code_source_t _code_source_add(_code_document_t *state, uint32_t limit);                                        // a source holding at most `limit` versions
        const _code_source_slot_t *_code_source_slot(const code_document_t &document, code_source_t source);            // null for a stale source
        const _code_sent_t *_code_source_held(const code_document_t &document, code_source_t source, uint64_t version); // the version and its bridge, if the source still holds it
        void _code_source_release(code_document_t *document, code_source_t source, uint64_t oldest);                    // every version before `oldest` let go, and any whose text is gone
        void _code_source_end(pyco::text::editor_t *editor, _code_document_t *state, code_source_t source);             // every version let go, the slot freed; `editor` null once free_code has freed it and its bridges with it
        void _code_sources_free(_code_document_t *state);                                                               // after the editor, whose bridges went with it
        // One source's change ranges that reach a window of lines, placed now: a
        // search for the first, and each after it in order until one begins past the window. Every
        // range of one source is placed once per walk, so the gutter asks one line and the minimap
        // its whole window, and neither reads a range that cannot reach it.
        struct _code_change_place_t
        {
            uint32_t first_line, last_line; // the lines its bytes are on now; a `removed` wedge's two are its line
            code_change_t kind;
            paint_t paint; // as published: {} is the kind's theme color (`_code_change_paint`)
        };
        struct _code_change_walk_t
        {
            const _code_source_slot_t *slot;
            const _code_sent_t *sent; // the version the ranges are in, and its bridge to now
            uint32_t index;           // the next range to place
            uint32_t first_line, last_line;
            uint32_t until; // the offset the window ends before: the start of the line after it
        };
        // ... and one source's styled ranges that reach a byte window, placed now, by the same walk.
        struct _code_style_walk_t
        {
            const _code_source_slot_t *slot;
            const _code_sent_t *sent;
            uint32_t index;
            uint32_t begin, until; // the window, now
        };
        bool _code_styles_begin(const code_document_t &document, code_source_t source, uint32_t begin, uint32_t end, _code_style_walk_t *walk); // false: nothing of it can be drawn
        bool _code_styles_next(const code_document_t &document, _code_style_walk_t *walk, uint32_t *from, uint32_t *to, const code_range_style_t **style);
        bool _code_changes_begin(const code_document_t &document, code_source_t source, uint32_t first_line, uint32_t last_line, _code_change_walk_t *walk);  // false: nothing of it can be drawn
        bool _code_changes_next(const code_document_t &document, _code_change_walk_t *walk, _code_change_place_t *out);                                       // the next that reaches the window
        bool _code_change_on(const code_document_t &document, const code_source_t *sources, uint32_t source_count, uint32_t line, _code_change_place_t *out); // the line's change: the first listed source's that covers it
        bool _code_changes_lane(const code_document_t &document, const code_source_t *sources, uint32_t source_count, const theme_t &tokens);                 // whether the change bar takes its lane
        paint_t _code_change_paint(const theme_t &tokens, const _code_change_place_t &change);                                                                // its paint, or the kind's color; unset where neither has one

        // intelligence.cpp: what a language provider brought. The debounce and the
        // acknowledgement rule are `analyse_code`'s (public, so a headless caller drives them);
        // these are what the document and the view reach it through.
        void _code_analysis_place(const code_document_t &document);                                          // what was published, placed for the text as it is now: once a version of it, and once a publish
        void _code_analysis_drop(_code_document_t *state);                                                   // the text was replaced whole: nothing published is about it
        void _code_analysis_free(_code_document_t *state);                                                   // and the closing call to the provider
        void _code_analysis_read(const code_document_t &document);                                           // take whatever the provider has published since the last look
        float64_t _code_analysis_due(code_document_t *document);                                             // the frame time the debounce may send at; infinity where nothing waits on a time
        bool _code_provider_fold_range(const code_document_t &document, uint32_t line, uint32_t *last_line); // the provider's range starting on the line, in current lines
        bool _code_provider_folds(const code_document_t &document);                                          // it answered fold ranges at all: its rule replaces the language's
        bool _code_provider_folds_awaited(const code_document_t &document);                                  // it publishes fold ranges and has not yet: no fold can be told until it does
        // The most severe diagnostic covering a byte range, for a row's squiggle and the gutter's
        // mark. `first` is where to start looking (a row walks its line in one pass).
        int32_t _code_diagnostic_first_at(const _code_document_t &state, uint32_t offset);
        void _code_diagnostic_lines(const pyco::text::buffer_t &buffer, uint32_t begin, uint32_t end, uint32_t *first, uint32_t *last); // the line of its first byte to the line of its last, `end` exclusive
        // The provider's token layers, read for this frame, and one line's colors:
        // the lexer's tokens with every layer laid over them per character, in the line's drawn
        // bytes (a preedit at `preedit_at` shifts what follows it), into the frame's arena. `lexer`
        // may be empty - past the highlighter's frontier, or a language with none - and the layers
        // still color the line.
        void _code_tokens_read(_code_frame_t *frame);
        // One layer of the provider's tokens, read where it lies, and placed for one line of the text
        // as it is now: what a reader with no frame - a fold, a gutter marker - and
        // the bracket walk read a layer through. False for a layer with nothing that can be placed:
        // none published, or published for a version no longer held.
        bool _code_layer_of(const code_document_t &document, pyco::text::token_layer_t layer, _code_layer_read_t *out);
        // draw.cpp / intelligence.cpp: where a line's color stops - the first byte past the
        // token bound on a line longer than it, where a lexer colors the text; false where none stops.
        bool _code_color_stops(const code_document_t &document, uint32_t line, uint32_t *at);
        uint32_t _code_layer_line(const code_document_t &document, const _code_layer_read_t &layer, uint32_t line, uint32_t bound, pyco::text::token_t *out, uint32_t capacity); // the line's first `bound` bytes
        // **Where a document's brackets come from**: the lexer, wherever the
        // language has one - a bracket is lexical, and a provider that calls a brace punctuation
        // must not break matching - else the provider's **syntax** layer, which a parser publishes
        // for the whole file and which is what has every bracket in it; the semantic layer is a
        // compiler's meaning, sparse and late, and names no brackets. One line's bracket tokens:
        // false when they cannot be told yet - past the highlighter's frontier (`advance` drives it,
        // as a fold the person asked for may), or no syntax layer placed yet.
        bool _code_brackets_lexical(const code_document_t &document);
        bool _code_bracket_tokens(code_document_t *document, uint32_t line, const pyco::text::token_t **tokens, uint32_t *count, bool advance); // in the document's scratch, valid until the next call
        bool _code_brackets_awaited(const code_document_t &document);                                                                           // from a syntax layer that a provider will publish and has not: a bracket fold waits for it
        uint64_t _code_brackets_version(const code_document_t &document);                                                                       // what the brackets were read from moves with: the syntax layer's version, 0 for the lexer
        uint32_t _code_line_colors(_code_frame_t *frame, uint32_t begin, uint32_t end, const pyco::text::token_t *lexer, uint32_t lexer_count, uint32_t preedit_at, uint32_t preedit_length,
                                   uint32_t drawn_length, const pyco::text::token_t **out);
        // The live queries: a question about a place, asked now, against an analysis that is about
        // an older text - so the place is mapped *backwards* through the journal first
        // (`text::unmap_offset`). Whether an exact preimage is required is the question being
        // asked: hover and definition need one, completion and signature help do not.
        bool _code_hover_at(const code_document_t &document, uint32_t offset, pyco::text::hover_t *out, allocator_t *scratch);
        uint32_t _code_completions_at(const code_document_t &document, uint32_t offset, string_t prefix, pyco::text::completion_t *out, uint32_t capacity, allocator_t *scratch,
                                      uint64_t *version = nullptr); // the version the answer reports, 0 = the version acknowledged
        bool _code_signature_at(const code_document_t &document, uint32_t offset, pyco::text::signature_t *out, allocator_t *scratch);
        bool _code_resolve(const code_document_t &document, uint64_t key, pyco::text::completion_t *out, uint64_t *version, allocator_t *scratch); // the provider's `resolve`: false while not yet
        // A byte of the text as it is now, as a byte of the version acknowledged - where a live question about it is
        // asked - and that version. False with nothing acknowledged yet or no longer held.
        bool _code_asked_offset(const code_document_t &document, uint32_t offset, uint32_t *at, uint64_t *version);
        // A range an answer gave in bytes of `version` (0 = the version acknowledged), placed now. `untouched`: only if
        // nothing touched it since (`bridge_map_untouched`). Otherwise its start before what was typed at it and its end
        // after, a word typed on included. False when the version is not held or the range is not inside its text.
        bool _code_answer_range(const code_document_t &document, uint64_t version, bool untouched, uint32_t *begin, uint32_t *end);
        struct _code_definition_t
        {
            bool found;
            bool local;                      // in this document: `offset` is a byte of the buffer as it is now
            uint32_t offset;                 //
            const char *path;                // in another file: the app's to open, and `position` is the provider's own
            pyco::text::position_t position; //
        };
        _code_definition_t _code_definition_at(const code_document_t &document, uint32_t offset, allocator_t *scratch);
        uint64_t _code_acknowledged(const code_document_t &document); // the version the live questions are asked in; 0 = none yet
        // The analysis's generation: moves at every provider set, every whole replacement of the text and every
        // publish taken. A version alone cannot tell two providers' answers apart - both are the buffer's version - so a
        // cache of a provider's answer keys on this beside it.
        uint64_t _code_analysis_serial(const code_document_t &document);
        // The two tooltips, both the component's rather than `ui::tooltip`'s: the anchor is a word
        // or a caret, neither of which is an element, and the hover's dwell is measured against
        // the *word* - `item_t::hover_time` never breaks as a pointer slides along a line, so it
        // would reach the delay for a word it has only just arrived at.
        void _code_hover_layer(_code_frame_t *frame, bool over_word, uint32_t word_begin, uint32_t word_end, rectangle_t word_box);
        void _code_signature_layer(_code_frame_t *frame);

        // find.cpp: the match list and the strip. `_code_find_synchronise` is what one frame
        // costs - the journal's records applied to the matches, the lines an edit wrote searched
        // again, and one budget's worth of the first walk - and it is a no-op with no query.
        // `_code_find_widget` declares the widget over the text, and `_code_find_top` runs what it asked for at the top of
        // the next frame, before anything is measured.
        void _code_find_synchronise(_code_frame_t *frame, bool advance);                  // advance: the first pass by one budget; false only maps the edits (the second call of a frame)
        void _code_find_ask(_code_frame_t *frame, builder_t builder, uint32_t last_line); // from the solve: the frame after, for a walk short of what is drawn (the rows to `last_line`, the strip)
        void _code_find_reset(_code_frame_t *frame);                                      // the query or the toggles changed: walk it again from the start
        void _code_find_seed(_code_frame_t *frame);                                       // the query from the selection, or the word under the caret
        bool _code_find_move(_code_frame_t *frame, bool forward);                         // the caret onto the next match either way, wrapping around
        void _code_find_replace(_code_frame_t *frame, bool all);                          // one match, or every one of them as a single undo step
        void _code_find_seek(_code_frame_t *frame, bool forward);                         // F3 with the strip shut: the file searched from the caret, a budget a frame
        void _code_find_top(_code_frame_t *frame);                                        // the widget's asks, a seek's next budget, the walk's, and typing's follow
        void _code_find_widget(_code_frame_t *frame, vector2_t viewport);                 // over the text at the view's top right, declared after it while the strip is open
        float32_t _code_find_room(const _code_frame_t &frame);
        // **Find in selection's range now** (`code_find_t::in_selection`): false where it is off or has no range yet.
        bool _code_find_scope(const _code_frame_t &frame, uint32_t *begin, uint32_t *end);
        // The scope's range taken from the primary selection at the next frame's top: `in_selection` turned on now, the
        // range there was let go so it is taken again.
        void _code_find_scope_again(_code_frame_t *frame); // points above line 1 while the widget is open: its height and a margin
        // **The view's scroll in the text's own points**: the container's offset less the room find keeps above
        // line 1, so line 1's top is 0 and the room is the negatives down to -room. Every read and write of the view's
        // container goes through these two; the declare callbacks shift the viewport they are handed the same way.
        scroll_offset_t _code_scroll(const _code_frame_t *frame);
        void _code_set_scroll(_code_frame_t *frame, scroll_offset_t at);
        float64_t _code_content_height(const _code_frame_t &frame, float32_t viewport_height); // the container's: the rows, the page past the end and the room
        // The top points a pinned band covers, drawn or not (`code_pinned_t`): what every reveal, a page and a centred
        // jump stand clear of.
        float32_t _code_pinned_cover(const _code_frame_t &frame, float32_t viewport_height);
        // Every match of `needle` **beginning** in [begin, end), appended in order - ending by `options.to`, which a
        // walk in budgets sets a needle past `end` so a match across a budget's edge is that budget's; -> where the next
        // budget begins: `end`, or past the last match where it reached over it, so none is found twice; where `limit`
        // matches were already held (`full`), the match that did not fit; where the list's room was refused (`refused`),
        // the match it was refused for - the list whole up to it, never a match dropped without a word. Shared by the find
        // list and the occurrences, so there is one loop over `buffer_find` and not two.
        uint32_t _code_scan_matches(const pyco::text::buffer_t &buffer, string_t needle, const pyco::text::find_options_t &options, uint32_t begin, uint32_t end, list_t<_code_match_t> *into,
                                    uint32_t limit, bool *full, bool *refused);
        // The word the caret is in, and its other occurrences over `[first_line, last_line]` with a
        // margin: recomputed when the word, the buffer or the range moves, and a scan of the
        // visible text when it is.
        void _code_occurrences_synchronise(_code_frame_t *frame, uint32_t first_line, uint32_t last_line, uint32_t shown_begin, uint32_t shown_end); // over the lines, no further than the margin from the bytes shown
        // The first match at or after an offset; -1 when there is none. A row asks it rather than
        // walking the list, or a file full of one word costs every row the whole list.
        int32_t _code_match_first_at(const list_t<_code_match_t> &matches, uint32_t offset);
        int32_t _code_find_first_at(const _code_find_walk_t &walk, uint32_t offset);
        // The match the person is on, **derived** and never kept: the one under the
        // primary selection, found by bisection - so it is right after any edit and after a walk
        // rebuilt from nothing. -1 when the selection is on none.
        int32_t _code_find_current(const code_document_t &document, const code_view_t &view, const _code_find_walk_t &walk);
        // What the strip's count says the person is on: the current match, or -1 on none, which it
        // says as "?". Its one choice is in find.cpp, said where it is made.
        int32_t _code_find_shown(const code_document_t &document, const code_view_t &view, const _code_find_walk_t &walk);
        // The jump a command made for the view, kept for the event: the stack is pushed by the
        // command itself. `location` for another file, which moves nothing.
        void _code_jumped(_code_frame_t *frame, uint32_t from, uint32_t to, const pyco::text::location_t &location = {});

        // navigation.cpp: the go-to popup, and the bracket walk the boxes and the two commands
        // share. The walk goes over the highlighter's tokens, so a bracket inside a string or a
        // comment is not a bracket, and is bounded by ui::BRACKET_MATCH_LINES each way.
        bool _code_brackets(_code_frame_t *frame, uint32_t *open_offset, uint32_t *close_offset);
        // view.cpp: one line's tokens for a walk that leaves the viewport - the highlighter's,
        // into the frame's own scratch, and `false` for a line its frontier has not reached (the
        // walk gives up and the next frame asks again, rather than driving the chain itself).
        bool _code_line_tokens(_code_frame_t *frame, uint32_t line, const pyco::text::token_t **tokens, uint32_t *count);
        string_t _code_brackets_of(const code_document_t &document); // the language's pairs, openers and closers alternating
        // The view's own state by the view's id, read-only: what the headless cases read the
        // match list and the strip's state through, the way tests/core reads the element tree.
        const _code_view_state_t *_code_view_state(builder_t builder, uint64_t view_id);
        void _code_go_to_popup(_code_frame_t *frame);

        // draw.cpp: the indentation a line's guides are drawn at, in columns. A blank line takes
        // the level of the next line that has one, so a guide runs *through* the blank lines
        // inside a block instead of breaking at every one of them - which is what makes the
        // guides read as the block they describe. Bounded by ui::CODE_GUIDE_LOOK_AHEAD.
        uint32_t _code_guide_columns(const pyco::text::buffer_t &buffer, uint32_t line, uint32_t tab_width);

        // draw.cpp: one row into its own buffer, and one gutter cell into its own. Both are given
        // the line they draw and nothing else about where they are: the row is placed by the
        // callback and clips its own drawing.
        void _code_draw_row(_code_frame_t *frame, builder_t builder, render_buffer_t buffer, const _code_row_t &row, const pyco::text::paragraph_t &paragraph, float32_t width); // builder: the solve's
        // `sticky`: per lane of the gutter's layout, the run's first line whose words stand at the lane's top this solve
        // (`code_gutter_lane_t::run`), UINT32_MAX for none - that line's own row draws none; null for no lane's.
        void _code_draw_gutter(_code_frame_t *frame, render_buffer_t buffer, uint32_t line, float32_t width, float32_t height, bool fold_marker, bool folded,
                               const uint32_t *sticky);
        void _code_draw_lane_text(_code_frame_t *frame, render_buffer_t buffer, const code_gutter_lane_t &lane, const char *text, rectangle_t area, bool underline);
        // The lane's `run` (set) for `line`: an earlier line of its run, or `line` exactly where a run begins; an answer past
        // `line` is `line`.
        uint32_t _code_lane_run(const code_gutter_lane_t &lane, uint32_t line);
        void _code_draw_wrap_mark(_code_frame_t *frame, render_buffer_t buffer, float32_t height); // a continuation row's cell: the mark that says the line goes on, in the numbers' lane

        // draw.cpp: the plate the ellipsis of a folded line sits on, in the row's own space (points
        // from the row's left edge). One definition, because the double click that opens the block
        // again has to land on exactly what the row drew - a second copy of the arithmetic would
        // drift the moment the mark did.
        rectangle_t _code_fold_mark(_code_frame_t *frame, const pyco::text::paragraph_t &paragraph, float32_t height, pyco::text::paragraph_t *glyph = nullptr);

        // ---- the code block (block.cpp) -------------------------------------------------
        // What the next frame does not compare, behind the entry's pointer: made with the entry, rebuilt in place when
        // the text changes, and given back by the kind's release hook. **It owns a copy of the text** - whole lines up to
        // CODE_BLOCK_MAXIMUM_LINES and CODE_BLOCK_MAXIMUM_BYTES - and the draw, inside `end`, reads that copy alone,
        // never the caller's text, which may be gone once `code_block` returns. **What identifies the copy lives beside
        // it** - the hash or version, length, tab width, language and the widths it gives - so no refused write can leave
        // the entry naming one text over a copy of another. Rebuilt in place, so a second declaration of one id in one
        // frame (the store's one-write rule broken) never reads what another freed; the draw reads every count from
        // here, never from what its call saw.
        struct _code_block_cache_t
        {
            allocator_t *allocator;
            // the copy and its lines
            char *text;          // whole lines, each with its break
            uint32_t copied;     // its bytes
            uint32_t line_count; // the lines `starts` and `entries` hold: what is drawn
            uint32_t more;       // the text's lines past the bounds: counted at the change, never copied
            uint32_t *starts;    // line_count + 1: each line's first byte in the copy, then the copy's end
            uint32_t *entries;   // line_count: each line's entry state, line 0's 0 - its exit state the next one's
            pyco::text::state_table_t states;
            // what it is a copy of, and what that gives
            uint64_t hash;    // the text's wyhash where the caller gave no version, else 0
            uint64_t version; // the caller's
            uint32_t length;  // the text's whole length, as handed
            uint32_t tab_width;
            const pyco::text::language_t *language; // as handed: null is plain
            uint32_t widest_cells;                  // the widest kept line's cells as drawn - its cut's and its mark's
            float32_t row, cell;                    // points: the grid the block was last declared on, what a point is answered by
            float32_t padding_left, padding_top;    // points: where that grid stands inside the block, as it was last declared
        };
        // The entry: **its bytes are what the next frame compares to stay at rest** - the cache it points at, and what
        // has been said once; a text changed is the cache's to tell (rebuilt in place, drawn the same frame), not the
        // entry's.
        struct _code_block_state_t
        {
            _code_block_cache_t *cache;
            uint64_t refused_face;    // the face the caller named and the block would not take: said where it first differs
            uint32_t stale_length;    // a length the caller's text had under a version it was copied at: said where it first differs
            uint32_t refused_width;   // the bits of a width the caller gave that is negative or not finite: said where it first differs
            uint32_t refused_padding; // the bits of the first padding edge the caller gave that is negative or not finite: said where it first differs
            bool unmeasured;          // the face measured no row or no cell: nothing drawn, said where it first differs
        };
        state_kind_t _code_block_kind(context_t owner);
        uint32_t _code_block_cells(string_t line, uint32_t tab_width); // a run's cells on the grid
        // A case's counters of what a block lays out - the lines, and their glyphs; null = none: what shows only the
        // clip's lines are, and a line's bound.
        void _code_block_laid_set(uint32_t *lines, uint32_t *glyphs = nullptr);
    } // namespace ui
} // namespace pyco
