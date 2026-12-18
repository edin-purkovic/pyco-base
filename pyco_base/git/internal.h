#pragma once
// pyco_base/git/internal.h - what the files of libpyco-git.a share: the context's and a repository's
// records, the one-shot command that create and open block on, and the rules that need no git - the version's words,
// rev-parse's lines, blame's C-quoting, the environment a child is given - compiled everywhere and asked by
// pyco-git-tests without a git.

#include "../pyco_git.h"

namespace pyco
{
    namespace git
    {
        // **What a cat-file child holds back**: at most this much of its output waits to be framed, and past it git blocks
        // in its write until a poll takes some. So one poll frames at most this much - a copy of a few milliseconds on
        // whatever thread polls - and a blob costs its own allocation and this, never twice its size.
        constexpr uint32_t _BATCH_OUTPUT_BYTES = 4u << 20;

        // A blob asked of a cat-file child, waiting for its answer: whose it is, and its name - asked again of a new
        // child when one before it was too large.
        struct _batch_ask_t
        {
            request_t request; // no longer held once cancelled: its answer is read and dropped
            char name[65];
        };

        // Where the answer at the front stands.
        enum class _frame_t : uint32_t
        {
            header = 0, // "<name> <type> <size>" or "<name> missing", up to its newline
            body,       // its bytes
            end,        // the newline after them
        };

        // **A repository's long-lived `cat-file --batch-command`**: started at its first blob, its asks in the order
        // written, the front one's answer framed as it comes.
        struct _batch_t
        {
            process::process_t child;
            _batch_ask_t *asks; // a ring of MAXIMUM_REQUESTS, allocated with the first child
            uint32_t front, count;
            _frame_t frame;
            char header[128];
            uint32_t header_length;
            uint64_t body_left; // the front answer's bytes still to come
            bool keep;          // they go into the front request's blob, or are dropped
            bool refused;       // the front request has failed already - not a blob - and its answer is read through
            list_t<char> error; // what it said since it started, at most COMMAND_ERROR_BYTES
            bool error_past;
        };

        struct git_context_t;

        // **A repository's stops** (pyco_git's trust, fixed at open): what every git command run for it is given over the
        // context's - trusted, or the stops with its own filter drivers neutralised - made once by `open` and never
        // changed. Counted, under the context's lock: the repository holds it, and so does every request it started, so
        // a request started later, or one still running when the repository is closed, never finds it freed.
        struct _stops_t
        {
            uint32_t holders;
            bool trusted;
            uint32_t stopped;     // STOPPED_*: what the repository's own config names that the stops turned off
            const char *count;    // "GIT_CONFIG_COUNT=<n>": the stops' pairs and the drivers' after them; null when trusted
            const char **entries; // the drivers' pairs, "GIT_CONFIG_KEY_<n>=..." and "GIT_CONFIG_VALUE_<n>=...", in order
            uint32_t entry_count;
            size_t bytes; // the one allocation: this record, `entries` and their text after it
        };
        // Taken and let go under the context's lock; the last let-go frees it. Null is no stops record (create's and
        // open's own commands, which run with every stop).
        _stops_t *_stops_hold(_stops_t *stops);
        void _stops_release(git_context_t *state, _stops_t *stops);
        // **Close ends what a repository still runs** (pyco_git D2), under the lock: each of its requests not yet taken
        // fails in words - "its repository was closed" - its command killed with its group, a parse in flight let finish
        // first, an answer had but not taken dropped. Nothing started for a repository answers after it is closed
        // (trust withdrawn is immediate). Its cat-file's asks fail so already (_batch_free).
        void _requests_closed(git_context_t *state, repository_t repository);
        // The drivers' pairs a repository needs at most: four for each of MAXIMUM_FILTER_DRIVERS.
        constexpr uint32_t _DRIVER_PAIRS = 4 * MAXIMUM_FILTER_DRIVERS;

        struct _repository_slot_t
        {
            char *root;             // allocated, as rev-parse gave it
            char *git_directory;    // allocated
            char *common_directory; // allocated
            object_format_t object_format;
            _batch_t batch;
            _stops_t *stops; // held: fixed at open (trust, the drivers neutralised)
        };

        // What a command answered: its output whole, and the start of its error stream for the words of a failure.
        struct _ran_t
        {
            bool started; // false: it could not be started, `system_error` says why
            int32_t system_error;
            int32_t code;      // its exit code; -1 when a signal or the limit ended it, or its output passed the bound
            bool timed_out;    // `seconds` passed
            bool stalled;      // a stream said nothing for `seconds`
            float64_t seconds; // the context's command_seconds, which it ran under
            bool too_much;     // its output passed COMMAND_OUTPUT_BYTES
            bool refused;      // a room refused: its arguments, its output's growth, or the copy of what it said
            char *output;      // allocated, zero-terminated past `length`; null when it could not be started
            uint32_t length;
            char *error; // allocated, zero-terminated: at most COMMAND_ERROR_BYTES of its error stream
            uint32_t error_length;
        };

        enum class _request_kind_t : uint32_t
        {
            status = 0,
            blob,     // as stored: asked of the repository's cat-file
            checkout, // a blob as checkout would write it: a one-shot `cat-file --filters`, its output the answer
            entry,
            changes,
            blame, // read as it comes, by the thread that polls: there is nothing to parse at its end
            log,   // read as it comes, its bytes let go as parts are taken
            refs,
            worktrees,
            write,             // a worktree added or removed, the index written: an answer of yes or git's words; add's existing-branch form checks the branch first
            ignore_sources,    // three short commands in turn, then two files read and parsed
            hunks,             // one file's `git diff -p`
            stash_list,        // `git stash list -z`, parsed into entries
            sync,              // fetch, pull or push (slice 2): short reads, the network part, pull's merge - stages in turn
            operation,         // an operation's abort, continue or skip: the state read, short reads, then the write - stages in turn
            conflict_checkout, // a side taken whole or the markers made again: the paths checked by two reads, then the write
            line_counts,       // `diff --numstat -z`: every changed file's added and removed lines
            switch_write,      // switch_to, or create_branch with BRANCH_SWITCH: the write under LC_ALL=C, its refusal read
            stash_push_write,  // refs/stash read, the push, refs/stash read again
            stash_apply_write, // stash@{index} read where `expected` is given, the apply, ls-files -u after a failure
            marker_sizes,      // `check-attr -z --stdin conflict-marker-size`, the paths on its input, its records checked against them
        };

        // Where a request is: its command running, its answer being parsed on a worker, its output whole and not parsed
        // (no jobs context: `take` parses it), parsed, or failed - `ran` says how, or `words`. A blob goes from running
        // to parsed or failed: its answer is framed as it comes, and there is nothing to parse.
        enum class _request_state_t : uint32_t
        {
            running = 0,
            parsing,
            collected,
            parsed,
            failed,
        };

        // **blame --incremental, read as it comes** (rules.cpp): entries of whole lines, each a header, the tags of a
        // commit the first time it is cited, and `filename` last. Spans are offsets into the output gathered so far,
        // which moves as it grows.
        struct _span_t
        {
            uint32_t at, length;
        };
        struct _blame_commit_record_t
        {
            _span_t name;
            bool uncommitted; // the null name: the contents' own lines
            bool described;   // its `author` read - which the first entry citing a commit gives
            _span_t author, author_mail, committer, committer_mail, summary;
            _span_t author_time, author_zone, committer_time, committer_zone; // as git wrote them: read by `_date` when handed over
        };
        struct _blame_range_record_t
        {
            uint32_t line, count, source_line;     // 0-based
            uint32_t commit;                       // in the reader's commits
            _span_t path, previous, previous_path; // the paths as git wrote them: quoted where it quotes
        };
        struct _blame_reader_t
        {
            uint32_t name_length;
            uint32_t at;   // the first byte not yet read
            bool in_entry; // a header read, and its `filename` not yet
            _blame_range_record_t entry;
            list_t<_blame_commit_record_t> commits;
            map_t<uint64_t, uint32_t> by_name; // a name's first sixteen digits -> its commit, its whole name compared
            list_t<_blame_range_record_t> ranges;
            uint32_t taken; // ranges handed over in parts so far
        };

        // **log -z with our format, read as it comes** (rules.cpp): ten fields a commit - nine with LOG_SUBJECTS - each
        // ended by a NUL, the last by -z's. **Each field is kept to its bound as its bytes come** (LOG_NAME_BYTES and the
        // rest): what is past it is dropped from the held bytes before more are read, and counted, so no record holds
        // more than the bounds' sum and every record is reached however long a stranger made it. A record is read once
        // all its fields have come. The held bytes are, in order: whole records not yet taken, then the record being read
        // from `at` - its fields so far, then the one being read from `field_at`, `field_kept` of its bytes kept.
        constexpr uint32_t _LOG_FIELDS = 10;
        struct _log_record_t
        {
            _span_t fields[_LOG_FIELDS]; // name, parents, author, mail, time, committer, mail, time, subject, body
            int64_t author_time, committer_time;
            int32_t author_zone, committer_zone;
            uint32_t parent_count;
            uint32_t cut;                       // LOG_CUT_* and LOG_UNREAD_*
            uint64_t subject_bytes, body_bytes; // whole, the dropped counted
            uint32_t end;                       // past its last NUL in the held bytes
        };
        struct _log_reader_t
        {
            uint32_t name_length;
            uint32_t field_count;          // 10, or 9 without bodies
            uint32_t at;                   // where the record being read begins
            uint32_t field;                // its field being read ...
            uint32_t field_at;             // ... which begins here
            uint32_t field_kept;           // ... its bytes kept so far
            uint64_t field_bytes;          // ... its bytes come so far, kept and dropped
            bool field_cut;                // ... and whether it met its bound
            _log_record_t record;          // the record being read: its fields so far
            list_t<_log_record_t> records; // read and not yet taken
        };

        struct _sync_state_t; // below: a sync's stages and what they said

        // ---- the operation in progress: abort, continue and skip ----

        enum class _operation_verb_t : uint32_t
        {
            abort = 0,
            proceed, // --continue
            skip,
        };
        // Where an operation's door is: `git ls-files -u -z` (every verb's first: a read, killable), then for continue of a
        // cherry-pick, a revert or am `git diff --cached --quiet HEAD`, then the write, whole.
        enum class _operation_stage_t : uint32_t
        {
            unmerged = 0,
            staged,
            act,
        };
        struct _operation_slot_t
        {
            _operation_verb_t verb;
            operation_t named; // the operation the person saw
            _operation_stage_t stage;
            operation_answer_t answer;
        };
        // Where a conflict checkout is: `git ls-files -u -z`, for `markers` `git ls-files --resolve-undo -z`, then the
        // write with the paths on its input.
        enum class _checkout_stage_t : uint32_t
        {
            unmerged = 0,
            resolved,
            act,
        };
        struct _checkout_slot_t
        {
            conflict_side_t side;
            _checkout_stage_t stage;
            string_t paths; // the paths as the write's input: each followed by a zero, allocated
            uint32_t path_count;
            list_t<char> unmerged; // ls-files -u's records, kept while the resolve-undo read runs
            conflict_checkout_t answer;
        };
        // **The paths checked against ls-files' records** (pure, for the tests): `unmerged` is `ls-files -u -z`'s,
        // `resolved` `ls-files --resolve-undo -z`'s (empty but for `markers`) - each `<mode> <object> <stage>\t<path>\0`.
        // ours and theirs: each path unmerged with that side's stage (2, 3); markers: each unmerged or resolved with a
        // conflict to put back. -> the refusal, `words` naming the first path that fails, escaped. A record not that
        // form is `failed`.
        checkout_refusal_t _checkout_check(string_t unmerged, string_t resolved, string_t paths, uint32_t path_count, conflict_side_t side, char *words, size_t capacity);
        // **The operation in progress** read from `git_directory`'s files (operation.cpp): each through no link, a regular
        // file alone and bounded, held to its form; presence decides the state - a link, a folder, a FIFO, one past its
        // bound or one the person may not read is there - and a value not of its form is left empty. **A fault** - a
        // refused room, a read that failed - is no state: false, `words` saying it, `*refused` for a room. Any thread.
        bool _operation_read(allocator_t *allocator, const char *git_directory, uint32_t name_length, operation_state_t *out, char *words, size_t capacity, bool *refused);
        // The pure rules, for the tests: a count (digits within UINT32_MAX, else 0), an object name (hex at the length, else
        // empty), a head-name (`refs/...` escaped and cut, else empty), sequencer/todo's first command.
        uint32_t _operation_count(const char *bytes, size_t size);
        void _operation_object(const char *bytes, size_t size, uint32_t name_length, char out[65]);
        void _operation_head_name(const char *bytes, size_t size, char out[OPERATION_NAME_BYTES]);
        operation_t _operation_todo(const char *bytes, size_t size);

        // ---- the work tree's writes that answer more than yes: a switch, a stash pushed, a stash applied ----

        enum class _tree_stage_t : uint32_t
        {
            before = 0, // a read: refs/stash (a push), or stash@{index} (an apply with `expected`)
            act,        // the write, whole
            after,      // a read: refs/stash again (a push), or ls-files -u (an apply that failed)
        };
        struct _tree_slot_t
        {
            _tree_stage_t stage;
            uint32_t flags;      // the door's own flags
            bool create;         // a switch: create_branch's BRANCH_SWITCH form
            bool has_start;      // ... with a start point
            uint32_t index;      // an apply's stash@{index}
            char expected[65];   // an apply's expected entry; "" = none asked
            char before[65];     // a push: refs/stash before it; "" = none
            char act_words[256]; // the write's words, kept through the read after it
            switch_t switched;
            stash_made_t made;
            stash_apply_t applied;
        };
        // **A switch's refusal read from git's error stream** (the C locale's words, the library's own reading): `local_changes`
        // for "Your local changes to the following files would be overwritten", `untracked_overwritten` for "untracked
        // working tree files would be overwritten", `failed` for anything else.
        switch_refusal_t _switch_refusal(const char *said, size_t length); // `said` the error stream, `length` its bytes

        struct _request_slot_t
        {
            allocator_t *allocator; // set while the slot is held: what destroy looks for
            _request_kind_t kind;
            // **A whole write** (pyco_git.h's `unfinished`): never killed - not by its output's bound, cancel, close or
            // destroy, which wait for it - and, once `orphaned` by a cancel, held by no handle (`_held` passes it by)
            // and read on by done, wait and unfinished until it exits, then let go.
            bool whole;
            bool orphaned;
            stash_list_t stashes;
            _request_state_t state;
            uint32_t name_length; // the repository's object names, which a parse checks
            process::process_t child;
            uint32_t output_bound; // COMMAND_OUTPUT_BYTES, or a checkout's blob_bytes
            list_t<char> output;   // as it comes, at most `output_bound`
            list_t<char> error;    // at most COMMAND_ERROR_BYTES
            bool error_past;
            _ran_t ran;               // how it ended, once it has: its words when it failed
            jobs::wait_group_t group; // the parse on a worker; the parse writes its answer and `parsed` alone while it runs
            bool parsed;
            char words[256]; // a parse's refusal, or how a blob failed
            // **A room of its own refused**, on whichever thread met it - its command's, its output's, a
            // copy of what a stage said, its parse's or its blob's: it failed with nothing written past the room, and
            // `take` says so through `*refused`.
            bool refused;
            status_t status;
            repository_t repository; // a blob's: whose cat-file answers it
            _stops_t *stops;         // held: its repository's, which every command it starts is given
            repository_t owner;      // the repository it asks: closing it fails what the request still runs
            blob_t blob;             // a blob's bytes come into `blob._text`, allocated at its header; a checkout's at its end
            string_t name;           // a checkout's object name, or an entry's path - the records are filtered to it: allocated, a zero after it
            bool index;              // an entry's: asked of the index (ls-files), not of a revision (ls-tree)
            entry_t entry;
            changes_t changes;
            _blame_reader_t blame; // a blame's entries so far, read from `output` as it comes
            _log_reader_t log;     // a log's commits read and not yet taken; `output` holds only what is unread
            refs_t refs;
            worktrees_t worktrees;
            hunks_t hunks;            // hunks': the answer, and which side was asked
            bool checking;            // add's existing-branch form: its branch being checked, the add next
            bool words_on_output;     // commit's: a failure with nothing on the error stream is said by the output's last line
            bool tracking;            // refs: REFS_TRACK asked
            uint32_t stage;           // ignore_sources: the command running, 0 to 2
            string_t stage_text[3];   // ... what each said, allocated, a zero after it
            int32_t stage_code[3];    // ... and how each ended
            ignore_sources_t sources; // ... the answer
            string_t branch;          // ... that branch's name, allocated, a zero after it: `name` holds the path
            string_t root;            // ... and where the add runs, allocated - and where an unborn HEAD's follow-up runs
            // **An unborn HEAD**: a request asked at HEAD - an entry's or changes' "HEAD", a log's or blame's empty
            // revision - that failed is followed up, `_unborn_follow_up`: its own words kept while HEAD is asked about, and
            // given back unless HEAD names a branch with no commit yet, which is an answer.
            bool at_head;
            uint32_t unborn_stage;        // 0 the request itself; 1 rev-parse --verify; 2 symbolic-ref; 3 changes again from the empty tree
            _ran_t asked_ran;             // the request's own ending, kept through the stages
            const char *empty_tree;       // changes': the empty tree's name in the repository's object format
            string_t to;                  // ... its `to`, allocated: `name` holds its path
            bool unborn;                  // a blame's answer: HEAD has no commit - `missing`
            _sync_state_t *sync;          // a sync's stages and what they said: its own allocation, let go with the request
            char *git_directory;          // a status's and an operation's: the worktree's own git directory, allocated, where the state is read
            _operation_slot_t *operation; // an operation's stages and its answer: its own allocation, let go with the request
            _checkout_slot_t *checkout;   // a conflict checkout's stages, paths and answer: its own allocation, let go with the request
            line_counts_t counts;         // line counts': the answer
            // **A history's reads** (commit_changes, hunks_between): past its output bound the answer is read in part - the
            // command killed, what came read to its last whole record or hunk - never failed whole.
            bool readable_cut;
            bool output_cut;          // ... and it was: the parse reads in part
            uint32_t entries_maximum; // commit_changes': COMMIT_CHANGES_MAXIMUM, or a case's
            bool between;             // hunks_between's: whole_only set on its answer
            marker_sizes_t markers;   // marker sizes': the answer - the paths asked in `name`, each ended by a zero
            uint32_t marker_count;    // ... and how many
            _tree_slot_t *tree;       // a switch's, a stash push's, a stash apply's stages and answer: its own allocation
        };

        struct git_context_t
        {
            context_t self;
            uint32_t context_id;
            allocator_t *allocator;
            char *program;          // allocated: the absolute path process::find_program gave for the description's
            char *hooks_path_entry; // allocated: "GIT_CONFIG_VALUE_2=" and `program` - core.hooksPath's stop
            jobs::context_t jobs;
            uint32_t blob_bytes;       // the description's, or BLOB_BYTES
            float64_t command_seconds; // the description's, or COMMAND_SECONDS
            version_t version;
            process::context_t processes; // the one I/O thread every command of this context runs on
            mutex_t mutex;                // the repositories and the requests
            pool_t<_repository_slot_t> repositories;
            pool_t<_request_slot_t> requests;
            // **For a case, and for nothing else** (`_history_bounds`): commit_changes' entries and hunks_between's bytes
            // in place of COMMIT_CHANGES_MAXIMUM and HUNKS_BETWEEN_BYTES, 0 for them - a cap reached without a commit of
            // ten thousand files or a diff of eight megabytes.
            uint32_t case_commit_changes_maximum;
            uint32_t case_commit_changes_bytes; // ... and commit_changes' output in place of COMMAND_OUTPUT_BYTES: its cut
            uint32_t case_hunks_between_bytes;
        };
        void _history_bounds(context_t context, uint32_t commit_changes_maximum, uint32_t commit_changes_bytes, uint32_t hunks_between_bytes);

        git_context_t *_context(context_t context);                            // a context held, or null (context.cpp)
        void _repository_free(git_context_t *state, _repository_slot_t *slot); // its strings let go and its slot freed (repository.cpp)
        void _requests_free(git_context_t *state);                             // every request still held let go: destroy's (request.cpp)

        // ---- a repository's cat-file (batch.cpp), each under the lock ----

        // A blob asked: its child started if it has none, `contents <name>` written, the ask put at the back. -> false
        // with the reason in `words` when no child could be started or written to.
        // `*refused` set where a room was refused: the ring's, or the child's arguments.
        bool _batch_ask(git_context_t *state, _repository_slot_t *repository, request_t request, const char *name, char *words, size_t capacity, bool *refused);
        // **The repository's answers moved on**: what its child has said so far framed into the asks' requests (at most
        // _BATCH_OUTPUT_BYTES), then its end judged once all it said is framed and its exit heard - a child that died,
        // or was killed by its stall limit (command_seconds, armed while asks are in flight), let go and what was in
        // flight failed in words.
        void _batch_advance(git_context_t *state, _repository_slot_t *repository);
        // The child let go - killed and reaped by the process thread - and every ask still in flight failed with
        // `reason`, and as refused where `refused` (a room of the child's refused); the ring kept for the
        // next child.
        void _batch_stop(git_context_t *state, _repository_slot_t *repository, const char *reason, bool refused = false);
        void _batch_free(git_context_t *state, _repository_slot_t *repository); // stopped, and the ring let go: close's and destroy's

        // ---- the one-shot command (command.cpp) ----

        // How a command runs: once, to its end - killed at command_seconds, its output held by the process thread up to
        // COMMAND_OUTPUT_BYTES as it comes - or as a repository's cat-file: its input piped, no limit to its life, and
        // _BATCH_OUTPUT_BYTES held, past which git waits.
        enum class _command_t : uint32_t
        {
            once = 0,  // to its end, killed at command_seconds
            batch,     // a repository's cat-file
            stream,    // read as it comes - a blame, a log: killed by its silence at command_seconds, never by its length
                       // (process::set_stall_limit, standing still while git waits for the app), and _BATCH_OUTPUT_BYTES
                       // held back past which git waits
            write,     // a worktree written: no limit at all - a write killed half-way leaves half a write
            sync,      // a fetch or a push (slice 2): no time limit, a stall limit of SYNC_STALL_SECONDS, and the environment
                       // of no prompt - GIT_ASKPASS empty, SSH_ASKPASS, SSH_ASKPASS_REQUIRE and DISPLAY taken out - and LC_ALL=C
            operation, // an operation's abort, continue or skip: as `write` - no limit at all - with no editor, GIT_EDITOR=: and
                       // GIT_SEQUENCE_EDITOR=: (git's own "no editor", which outranks core.editor, VISUAL and EDITOR)
        };

        // **git started** with `arguments` after the program, in `directory` (0: the app's), with the environment a git
        // child is given (_environment_make) and `environment_entry` over it when there is one, its output and error
        // piped, run as `command` says - a one-shot's input piped too when `input_bytes` is not 0, bounded at that. ->
        // false with `system_error` set when it could not be started, or with `*refused` set where its arguments' room
        // was refused: nothing started.
        // `stops`: the repository's (`_stops_t`), or null for every stop and no driver of a repository's - create's
        // `git version` and open's own commands, which run before trust belongs to anything.
        bool _start(git_context_t *state, const _stops_t *stops, const char *directory, const char *const *arguments, uint32_t count, _command_t command, uint32_t input_bytes, process::process_t *child, int32_t *system_error, bool *refused, const char *environment_entry = nullptr);
        // A stream's bytes so far onto `bytes`, at most `bound` held; past it the rest is read and dropped, `past` set.
        // **A growth refused** ends it as the bound does: the chunk dropped, nothing written past the room,
        // `past` and `refused` set.
        void _drain(process::context_t processes, process::process_t child, process::stream_t stream, list_t<char> *bytes, uint32_t bound, bool *past, bool *refused);
        // ... and a stream's: at most `bound` held, the rest left in the pipe for git to wait on - back-pressure, never
        // a failure. -> false where a growth was refused: the chunk dropped, nothing written past the room.
        bool _drain_within(process::context_t processes, process::process_t child, process::stream_t stream, list_t<char> *bytes, uint32_t bound);
        char *_terminated(allocator_t *allocator, const list_t<char> &bytes); // a copy, zero-terminated past its length; null where its room was refused

        // **git run once, to its end**: `arguments` after the program, in `directory` (0: the app's), with the
        // environment a git child is given (_environment_make), its output and error read whole. Blocks, at most
        // command_seconds: never on a jobs worker. -> ran->started; a room refused sets `ran->refused`, its
        // output and error then let go.
        bool _run(git_context_t *state, const char *directory, const char *const *arguments, uint32_t count, _ran_t *ran, const char *environment_entry = nullptr);
        void _ran_free(git_context_t *state, _ran_t *ran);
        // A failed command in words: how it ended, and the first line of what it said on its error stream - shown,
        // never parsed but in one place (_no_work_tree_said). Into `words`.
        void _ran_words(const _ran_t &ran, char *words, size_t capacity);

        // ---- the rules that need no git (rules.cpp) ---- **Every reader below has its rooms before it writes**:
        // refused, it answers false with `*refused` set where given and the room named in `words`, its result
        // empty and nothing written through.

        // `git version`'s answer: "git version 2.50.1 (Apple Git-155)", "git version 2.45.1.windows.1",
        // "git version 2.36.0.rc2" - the first three numbers, a missing third read as 0.
        bool _version_parse(const char *text, size_t length, version_t *version);
        bool _version_at_least(version_t version, version_t minimum);

        // **rev-parse's four lines**, asked in this order: `--show-toplevel`, `--absolute-git-dir`, `--git-common-dir`,
        // `--show-object-format`, each ended by a newline. Exactly four, each not empty and absolute, and a format
        // git names - else refused: a path with a newline in it cannot be told from two, and is refused whole. Views
        // into `text`.
        struct _discovered_t
        {
            string_t root, git_directory, common_directory;
            object_format_t object_format;
        };
        bool _discovery_parse(const char *text, size_t length, _discovered_t *discovered);

        // **status --porcelain=v2 -z's records**, each ended by a NUL: the "# branch." and "# stash" headers (others
        // skipped, as git asks of a parser), then "1", "2" (its original path the next record), "u", "?" and "!". A
        // path is the rest of its record, spaces and all. Object names at `name_length`, modes six octal digits, a
        // score 0 to 100. `text` is `length` bytes and a zero past them, allocated `length + 1` from `allocator`; on
        // success `status` owns it and every string_t points into it. -> false with the record in `words`.
        bool _status_parse(allocator_t *allocator, char *text, uint32_t length, uint32_t name_length, status_t *status, char *words, size_t capacity, bool *refused = nullptr);

        // A full object name: `name_length` hexadecimal digits, either case - git takes both. The one rule that keeps
        // anything else ("HEAD", a prefix, a name with a newline and a second command after it) from being written.
        bool _object_name_valid(string_t name, uint32_t name_length);

        // **cat-file's header for one answer**, its newline taken off: "<name> <type> <size>" - type blob, tree, commit
        // or tag, size in decimal - or "<name> missing" (the name as it was asked, either case). The name is not
        // compared with the ask's: answers are matched by their order alone, git's contract. -> false for anything
        // else.
        struct _batch_header_t
        {
            bool missing;
            string_t type;
            uint64_t size;
        };
        bool _batch_header_parse(string_t line, uint32_t name_length, _batch_header_t *header);
        // **git's bytes as a failure's words quote them**: at most `most` of `length` bytes - a
        // quote ends at what came, since a streamed list has nothing after its length and a line or a record ends where
        // its own length says - so a path, a ref or a line of git's error stream in a log line never colors, moves or
        // clears a terminal's text:
        // - a C0 control (below 0x20) and 0x7f written `\xHH`, a backslash `\\`;
        // - a well-formed UTF-8 sequence as it is, but U+0080-U+009F's - the C1 controls, 0x9b among them a CSI -
        //   each byte `\xHH`; and every byte from 0x80 up that is no part of a well-formed sequence `\xHH`, an 8-bit
        //   terminal's C1 control among them;
        // - a cut at `most`, or at `capacity`, backs off to a sequence's start: no sequence and no escape is cut, so a
        //   quote never ends in half of one another quote could complete.
        // Always terminated within `capacity` (more than 0). Each source byte writes at most 4 bytes. -> `out`.
        const char *_quoted(char *out, size_t capacity, const char *bytes, size_t length, uint32_t most);
        constexpr size_t _QUOTED_BYTES = 4 * 60 + 1; // 60 source bytes at most, each 4 bytes at most (`\xHH`), and the zero
        // What framing a run of cat-file's bytes came to.
        enum class _framed_t : uint32_t
        {
            going = 0, // every byte taken
            lost,      // something no answer of git's looks like: `words` says what
            too_large, // the front answer's size is past blob_bytes, `size`: the rest of the run is its
        };
        // A run of cat-file's output, `length` bytes and nothing after them, framed into the front asks' requests
        // (batch.cpp says how); internal for the runner's cases.
        _framed_t _frame(git_context_t *state, _repository_slot_t *repository, const char *bytes, uint32_t length, uint64_t *size, char *words, size_t capacity);

        // **What `ls-tree -z` (`index` false: "<mode> <type> <name>\t<path>") or `ls-files -s -z` (true: "<mode>
        // <name> <stage>\t<path>") said**, NUL-ended records, kept to those whose path is `path` exactly - a directory's
        // path lists its children, which are not it. None is `missing`; the index's stages 1-3 a conflict. `text` as
        // _status_parse's: on success `entry` owns it. -> false with the record in `words`.
        bool _entry_parse(allocator_t *allocator, char *text, uint32_t length, uint32_t name_length, string_t path, bool index, entry_t *entry, char *words, size_t capacity); // it has no room of its own

        // **A raw diff's records, -z** (`diff-tree`, `diff-index`): ":<mode> <mode> <name> <name> <letter>[score]",
        // NUL, its path, NUL - and for a rename or a copy the path it came from first and then where it went, each
        // NUL-ended. A side the path is not on has mode 000000 and the null name, read as 0 and empty. `text` as
        // _status_parse's: on success `changes` owns it. -> false with the record in `words`.
        // `maximum` entries at most (0: any), the rest `more`; `cut_short`: the output was cut at its bound - read to its last
        // whole record, `more` set - never a failure for a record the cut ended.
        bool _changes_parse(allocator_t *allocator, char *text, uint32_t length, uint32_t name_length, changes_t *changes, char *words, size_t capacity, bool *refused = nullptr, uint32_t maximum = 0,
                            bool cut_short = false);
        // **`diff --numstat -z`'s records**: `<added>\t<removed>\t<path>\0`, or a rename's `<added>\t<removed>\t\0<from>\0<to>\0`,
        // a binary's counts `-` and `-`. Each count digits, at most nine; at most LINE_COUNTS_MAXIMUM kept, `more` past it.
        // `text` as _status_parse's: on success `counts` owns it. -> false with what was wrong in `words`.
        bool _line_counts_parse(allocator_t *allocator, char *text, uint32_t length, line_counts_t *counts, char *words, size_t capacity, bool *refused = nullptr);

        // **blame --incremental's lines read**, from `reader->at` to the last newline of `text` (`length` bytes): each
        // header's numbers at least 1; the tags git documents of a commit read (author, author-mail, author-time,
        // author-tz, the committer's four, summary, previous) and any other skipped, as git asks; `filename` ending the
        // entry, whose commit must have been described by then. -> false with what was wrong in `words`.
        void _blame_reader_init(_blame_reader_t *reader, allocator_t *allocator, uint32_t name_length);
        void _blame_reader_free(_blame_reader_t *reader);
        bool _blame_read(_blame_reader_t *reader, const char *text, uint32_t length, char *words, size_t capacity, bool *refused = nullptr);
        // The ranges read since the last part, as a blame_t of its own - its commits and its strings, the paths
        // unquoted, in one allocation from `allocator` - and `taken` moved past them. -> false with the path that
        // would not unquote in `words`.
        bool _blame_part(_blame_reader_t *reader, const char *text, allocator_t *allocator, blame_t *part, char *words, size_t capacity, bool *refused = nullptr);

        // **log's records read** from what has come onto `bytes` since the last read - the held output, which it cuts: each
        // field kept to its bound, the rest dropped and `bytes` shortened to what is kept. The name and each parent at
        // `name_length`, the times decimal. -> false with the record in `words`.
        void _log_reader_init(_log_reader_t *reader, allocator_t *allocator, uint32_t name_length, bool bodies = true);
        void _log_reader_free(_log_reader_t *reader);
        bool _log_read(_log_reader_t *reader, list_t<char> *bytes, char *words, size_t capacity, bool *refused = nullptr);
        // The first `most` records read (every one with 0) as a log_t of its own, in one allocation, and let go: their
        // bytes taken off the front of `bytes`, and what is left - records and the one being read - moved down to match.
        bool _log_part(_log_reader_t *reader, list_t<char> *bytes, allocator_t *allocator, uint32_t most, log_t *part, bool *refused = nullptr);

        // **for-each-ref's records**: nine NUL-separated fields a line (name, type, object, peeled, symbolic, HEAD's
        // mark, upstream, track, subject), the track strict - empty, "gone", "ahead N", "behind N" or "ahead N, behind
        // M" and nothing else - and `tracked` only when the track was asked for (`tracking`): with no track asked, an
        // empty one is no answer. `text` as _status_parse's: on success `refs` owns it.
        bool _refs_parse(allocator_t *allocator, char *text, uint32_t length, uint32_t name_length, bool tracking, refs_t *refs, char *words, size_t capacity, bool *refused = nullptr);
        bool _track_parse(string_t track, ref_t *ref); // the track's five forms into `ref`; false for anything else
        // `git stash list -z --format=%gd%x1f%H%x1f%ct%x1f%gs`: records ended by a zero, each `stash@{n}`, a unit
        // separator, the entry's commit (hex at `name_length`), a unit separator, the time in decimal, a unit separator,
        // the subject - read strictly, anything else failing in words. At most STASH_LIST_MAXIMUM kept, `more` set past
        // it. `text` as _status_parse's: on success `stashes` owns it.
        bool _stash_list_parse(allocator_t *allocator, char *text, uint32_t length, uint32_t name_length, stash_list_t *stashes, char *words, size_t capacity, bool *refused = nullptr);
        // **A `conflict-marker-size` value by git's rule** (pyco_git.h's marker sizes): check-attr's info field -
        // "unspecified", "set", "unset" or the value - into its kind and the size a scan takes.
        marker_size_kind_t _marker_size_of(string_t value, uint32_t *size);
        // `git check-attr -z --stdin conflict-marker-size`'s records: three zero-ended fields each - the path, the
        // attribute's name, its info - **one a path asked, in the order asked, each path the one asked byte for byte**:
        // `asked` holds the `asked_count` paths, each ended by a zero. Anything else fails in words, never an answer
        // indexed with. `text` as _status_parse's: on success `sizes` owns it.
        bool _marker_sizes_parse(allocator_t *allocator, char *text, uint32_t length, string_t asked, uint32_t asked_count, marker_sizes_t *sizes, char *words, size_t capacity, bool *refused = nullptr);

        // **git's default core.excludesFile** (path.c's xdg_config_home): `xdg`/git/ignore when XDG_CONFIG_HOME is set
        // and not empty, else `home`/.config/git/ignore, else none (false). Into `out`.
        bool _excludes_default(const char *xdg, const char *home, char *out, size_t capacity);
        // **`git config -z --show-origin --path --get core.excludesFile`'s answer**: "<origin>" NUL "<value>" NUL, the
        // origin "file:<path>" read as the path - any other kind of origin kept as it is. -> false for anything else.
        bool _excludes_setting(string_t output, string_t *origin, string_t *value);

        // **worktree list --porcelain -z's records**: NUL-ended fields, an empty one ending a worktree - `worktree`
        // first, then `HEAD`, `branch` or `detached`, `bare`, `locked` and `prunable` with their reasons; any other
        // skipped. `text` as _status_parse's: on success `worktrees` owns it.
        bool _worktrees_parse(allocator_t *allocator, char *text, uint32_t length, uint32_t name_length, worktrees_t *worktrees, char *words, size_t capacity, bool *refused = nullptr);

        // **`git diff -p`'s answer for one file** (hunks): nothing for no change; "* Unmerged path" (--cached) or
        // "diff --cc" for a conflict, `whole_only`; else one "diff --git" header - "new file mode", "deleted file mode",
        // a mode 160000 or "Binary files" make it `whole_only` - then its hunks, each "@@ -a[,b] +c[,d] @@" and lines
        // that hold exactly those counts: " " or an empty line on both sides, "-" the old, "+" the new, and a "\" line
        // after one. A second file, a count past its lines, a line of another kind, an output not ended by a newline:
        // false with what was wrong in `words`. `text` as _status_parse's: on success `hunks` owns it.
        // `cut_short`: the output was cut at its bound - read to its last whole hunk, `cut` set - never a failure for the
        // hunk or the line the cut ended.
        bool _hunks_parse(allocator_t *allocator, char *text, uint32_t length, side_t side, hunks_t *hunks, char *words, size_t capacity, bool *refused = nullptr, bool cut_short = false);

        // **A name blame C-quoted**, back to its bytes (git's quote.c, quote_c_style): one in double quotes has `\a`
        // `\b` `\t` `\n` `\v` `\f` `\r` `\"` `\\` and three octal digits for a byte; one without quotes is as it is.
        // core.quotePath decides only whether an é is quoted too, which this reads either way. `out`
        // holds `length` bytes, which no unquoted name is longer than. -> false for an escape git never writes or a
        // quote not closed.
        bool _unquote(const char *text, size_t length, char *out, size_t *out_length);

        // **Whether a rev-parse that failed said "no work tree"**: git's error stream, asked in the C locale
        // (LC_ALL=C, so its words are its own untranslated ones, the same in every language and every git from 2.36
        // on). A directory under no repository - "fatal: not a git repository (or any of the parent directories)", or
        // "(or any parent up to mount point ...)" - and a `.git` directory or a bare repository - "fatal: this
        // operation must be run in a work tree". **The "(" is the line**: a `.git` file naming a directory that is
        // not there says "fatal: not a git repository: <path>", which is a broken link, a failure.
        bool _no_work_tree_said(const char *said);

        // **The environment a git child is given** over the app's (process::spawn_description_t::environment):
        // - a hook's GIT_DIR and its kin, GIT_CONFIG_PARAMETERS and GIT_CONFIG_COUNT removed, and the GIT_CONFIG_KEY_n /
        //   GIT_CONFIG_VALUE_n pairs below `config_count` - the app's GIT_CONFIG_COUNT (null for none), the first
        //   _CONFIG_PAIRS of them;
        // - GIT_TERMINAL_PROMPT=0 (rules.cpp says why; no pager, as no output is a terminal);
        // - **the stops**, pyco base's own, which no file of a repository's outranks:
        //   GIT_NO_LAZY_FETCH=1 and GIT_ALLOW_PROTOCOL=no_protocol, and pairs in the command's scope -
        //   safe.bareRepository=explicit, core.fsmonitor=false, core.hooksPath `hooks_path_entry` (the context's
        //   "GIT_CONFIG_VALUE_2=<program>"), fetch.bundleURI and mailmap.file empty - so a folder the person opened
        //   starts no program of its config's and opens no file it names outside itself, at any command.
        // The child's PATH is process's rule: its absolute entries alone (process::spawn).
        constexpr uint32_t _CONFIG_PAIRS = 64;
        // ---- sync: fetch, pull and push (slice 2) ----

        enum class _sync_kind_t : uint32_t
        {
            fetch = 0,
            pull,
            push,
        };
        // Where a sync is. The reads are short and killable - each passes `--no-optional-locks` or takes no lock - the
        // network part is stopped with SYNC_STOP_GRACE_SECONDS (SIGTERM, then a kill), pull's merge is whole.
        enum class _sync_stage_t : uint32_t
        {
            remotes = 0, // `git remote`: a remote given is one of the repository's own, its exact name
            head,        // `git symbolic-ref -q HEAD`: the branch, or detached
            branch,      // `git for-each-ref` of that branch: its upstream, the upstream's remote and ref, ahead and behind
            before,      // the remote-tracking refs and tags before the fetch
            network,     // `git fetch` or `git push`
            after,       // ... and after it
            counted,     // pull: the branch read again after the fetch, to decide
            merge,       // pull: `git merge --ff-only --no-edit @{upstream}`, whole
            finish_head, // the branch as it stands after - refused or not
            finish_branch,
        };
        struct _sync_change_span_t
        {
            uint32_t name, name_length; // in `change_text`
            ref_change_t change;
            uint32_t old_name, old_length, new_name, new_length;
        };
        struct _sync_state_t
        {
            _sync_kind_t kind;
            _sync_stage_t stage;
            uint32_t flags;
            string_t remote;     // given, or decided (publish's origin, pull's upstream remote): allocated, a zero after it; empty = git's choice
            bool remote_checked; // `remotes` answered: it is the repository's own
            string_t head_ref;   // refs/heads/<branch>: allocated; empty = detached or not read yet
            string_t upstream;   // the branch's upstream, full name: allocated
            string_t upstream_remote, upstream_merge;
            bool tracked, gone;
            uint32_t ahead, behind;
            list_t<char> before; // the refs before a fetch, as for-each-ref said them
            bool cut;            // a refs read past its bound: no changes, `more`
            list_t<_sync_change_span_t> changes;
            list_t<char> change_text;
            bool more;
            sync_refusal_t refusal;
            char refusal_words[SYNC_WORDS_BYTES];
            // The network part's error stream, read as it comes: progress lines (ended by \r) apart, the rest - the
            // lines ended by \n - kept last, as a ring, escaped, for the words and the two marker lists.
            char line[1024];
            uint32_t line_length;
            bool line_past;
            char progress[SYNC_PROGRESS_BYTES];
            char ring[SYNC_WORDS_BYTES];
            uint32_t ring_length;
            bool stopped; // cancelled while in the network part: SIGTERM sent, the stages after it never started
        };
        // The network part's error stream taken in: its lines split at \r (progress: the newest kept) and \n (kept last,
        // in the ring), each escaped and cut at a line's room.
        void _sync_error_read(_sync_state_t *sync, const char *bytes, uint32_t length);
        // Which refusal git's words say, read from the ring - never anything but the two marker lists, under LC_ALL=C:
        // `credentials`, `unreachable`, else `failed`.
        sync_refusal_t _sync_words_refusal(const char *ring, uint32_t length);
        // The words a refusal shows: the ring's last `fatal:` or `error:` line, else its last line.
        void _sync_words(const char *ring, uint32_t length, char *out, size_t capacity);
        // **push --porcelain's line for `to`**: `<flag>\t<from>:<to>\t<summary>[ (<reason>)]`. -> true where a line for it
        // was found: `*refusal` none, rejected, remote_rejected or failed; `*change` and `*changed` for a pushed ref; the
        // reason escaped into `reason`. False for output with no such line (git failed before it pushed anything).
        bool _push_porcelain_parse(const char *text, uint32_t length, string_t to, sync_refusal_t *refusal, ref_change_t *change, bool *changed, char *reason, size_t capacity);
        // **The refs before and after**, each for-each-ref's `<object name> <ref name>` lines sorted by name, diffed into
        // `changes` (spans into `text`): added, moved, removed. At most SYNC_CHANGES_MAXIMUM, `*more` past it. -> false
        // where a line is not that form or a room was refused (`*refused`).
        bool _refs_diff(const char *before, uint32_t before_length, const char *after, uint32_t after_length, list_t<_sync_change_span_t> *changes, list_t<char> *text, bool *more, bool *refused);
        // A for-each-ref line of the branch: `<ref>\0<upstream>\0<remote name>\0<remote ref>\0<track>`. -> false where it
        // is not that form.
        bool _branch_line_parse(string_t line, string_t *ref, string_t *upstream, string_t *remote, string_t *merge, string_t *track);

        constexpr uint32_t _ENVIRONMENT_FIXED = 30; // the removals, the stops, a sync's five (_command_t::sync) or an operation's two, and the one entry a command adds
        struct _environment_t
        {
            const char *entries[_ENVIRONMENT_FIXED + 2 * _CONFIG_PAIRS + 2 * _DRIVER_PAIRS];
            uint32_t count;
            char pairs[2 * _CONFIG_PAIRS][32]; // the removed pairs' names
        };
        void _environment_make(const char *config_count, const char *hooks_path_entry, const _stops_t *stops, _environment_t *environment);
    } // namespace git
} // namespace pyco
