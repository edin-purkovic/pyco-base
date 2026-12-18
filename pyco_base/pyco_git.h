#pragma once
// pyco_git.h - git, through the git program (libpyco-git.a).
//
// The tree's status, the gutter against HEAD, blame, log, worktrees for sessions: an editor needs git, and this is
// it **through the `git` program and its machine-readable output** - never a reimplementation of git's object store.
// The program is the reference: it reads every repository format and extension, where a library of its own would
// lag it. An opt-in archive beside pyco_svg.h and pyco_json.h: an app links it only when it speaks git, and
// pyco-link-tests keeps the core from reaching it. See docs/git.md.
//
// **The floor is git 2.38** (October 2022: `safe.bareRepository`, the stop an older git ignores, so a bare repository a
// folder brings inside itself would be read there; `cat-file --batch-command` and `worktree list --porcelain -z` are
// 2.36's), asked once at create and refused in words that name the version found. Reads, worktrees added and removed,
// and the index written - paths and hunks staged and unstaged, and committed - on a trusted handle alone.
//
// **What a git child is given.** The app's environment without a hook's `GIT_DIR`, `GIT_WORK_TREE`, `GIT_INDEX_FILE`,
// `GIT_OBJECT_DIRECTORY`, `GIT_ALTERNATE_OBJECT_DIRECTORIES`, `GIT_COMMON_DIR`, `GIT_NAMESPACE` and `GIT_PREFIX` - an
// app started by a hook or by `rebase -x` has them, and every command would answer about another repository - nor
// `GIT_CONFIG_PARAMETERS` and `GIT_CONFIG_COUNT` with its `GIT_CONFIG_KEY_n` / `GIT_CONFIG_VALUE_n`; with
// `GIT_TERMINAL_PROMPT=0`, and **the stops** (docs/git.md): no program and no file outside the
// repository its config names - no lazy fetch (a partial clone's lacking blob is `missing`), no monitor, hook, textconv
// or ignored-revisions file, no mailmap file, no bare repository found by walking up - and PATH's absolute entries alone.
// No `-c` setting: each form read is one no setting changes - -z's, cat-file's, blame's quoted names in either of
// core.quotePath's forms - each shown. The person's own configuration applies, and where it decides
// *what* is shown - an excludes file, `submodule.<name>.ignore`, the work tree's .mailmap - it is the project's word, as
// in their own git. No locale is forced: only machine forms are read, and what git says on its error stream is shown,
// its control bytes escaped, never parsed.
//
// **Paths are bytes as git gives them**: repository-relative with `/`, unquoted (`-z` everywhere), never re-encoded
// - on macOS git's names are NFC (`core.precomposeUnicode`) whatever the disk says.
//
//     git::context_t git = git::create({.allocator = allocator});       // asks `git version`: invalid below 2.38
//     git::repository_t repository = git::open(git, "/work/project/src"); // the work tree around a directory
//     if (git::is_valid(git, repository)) { ... git::root(git, repository) ... }
//     git::close(git, repository);
//     git::destroy(git);

#include "pyco_base.h"

namespace pyco
{
    namespace git
    {
        struct version_t
        {
            uint32_t major, minor, patch;
        };
        constexpr version_t MINIMUM_VERSION = {2, 38, 0};    // safe.bareRepository, which an older git ignores; cat-file --batch-command and worktree list --porcelain -z (2.36)
        constexpr uint32_t MAXIMUM_CONTEXTS = 4;             // git contexts alive at once, each with its process context's thread
        constexpr uint32_t MAXIMUM_REPOSITORIES = 64;        // per context, open at once
        constexpr float64_t COMMAND_SECONDS = 30.0;          // where the description says none: a command's limit, past which it is killed and fails in words
        constexpr uint32_t COMMAND_OUTPUT_BYTES = 64u << 20; // a one-shot command's output, at most: past it the command fails in words
        constexpr uint32_t COMMAND_ERROR_BYTES = 4u << 10;   // what of its error stream is kept for the words of a failure
        constexpr uint32_t BLOB_BYTES = 64u << 20;           // a blob read whole, at most, where the description says none: past it the request fails in words
        constexpr uint32_t MAXIMUM_FILTER_DRIVERS = 64;      // a repository's own filter drivers an untrusted open neutralises, at most: past it open fails in words

        struct context_t
        {
            handle_t handle;
        };
        struct repository_t
        {
            handle_t handle;
        };

        struct description_t
        {
            allocator_t *allocator; // the context's records, repositories and results; 0 -> default
            // The git program: a path - a relative one from the app's working directory - or 0 for `git` on the app's PATH,
            // its absolute entries alone. Found once, by process::find_program, when the context is made, and that file
            // started ever after: never a `git` a repository holds.
            const char *program;
            const char *name; // its process context's thread, "<name> processes"; 0 -> "git"
            // Where a request's output is parsed: a worker of this pool, its result made with
            // `allocator`. Invalid -> `take` parses on the thread that calls it.
            jobs::context_t jobs;
            uint32_t blob_bytes; // a blob read whole, at most: past it the request fails in words naming its size; 0 -> BLOB_BYTES
            // A command's limit: a one-shot killed past it, a cat-file killed when it says nothing for it while asked. A
            // network file system or a slow promisor remote wants more. 0 -> COMMAND_SECONDS
            float64_t command_seconds;
        };

        // The object names a repository uses: 40 hexadecimal digits, or 64 in a SHA-256 repository.
        enum class object_format_t : uint32_t
        {
            sha1 = 0,
            sha256,
        };

        // **A refused room is told from every other failure**: create, open, every request and every take
        // and take_part end with `bool *refused`, written always where given - true only where a room of the context's
        // allocator was refused, on whichever thread met it. error() says so too, nothing was written past the room, no
        // git was started without its arguments, and the same ask made again with the room had is whole. No git, an old
        // git, no work tree, git's own refusal, a command past its time and a full queue (MAXIMUM_REQUESTS) leave it
        // false: an app asks again on `refused`, and says the error otherwise.
        //
        // **Asks `git version` once, and blocks for it** (at most `command_seconds`): invalid + error() when no git can be
        // started - not found on PATH, or `program` not one - or it is older than MINIMUM_VERSION, in words that name it.
        context_t create(const description_t &description = {}, bool *refused = nullptr);
        // Closes every repository; kills and reaps whatever it still runs - but **a whole write** (`unfinished`, below),
        // which it first waits for, with no bound.
        void destroy(context_t context);
        bool is_valid(context_t context);
        version_t version(context_t context);

        // **The work tree around `directory`, found as git finds it, and blocks for it** - one `git rev-parse`: a
        // subdirectory's repository, a linked worktree (its `.git` a file naming `.git/worktrees/<name>`) and a submodule
        // (`.git/modules/<name>`) each by its own `.git`. **Outside every work tree** - a directory in no repository, one
        // under GIT_CEILING_DIRECTORIES', a bare repository's directory, a `.git` directory itself - **is an answer, not a
        // failure**: invalid with `*out_no_work_tree` true, error() untouched and nothing logged. A failure -
        // no git to start, a `.git` file naming nowhere, a repository git refuses (safe.directory), a command past its
        // time - is invalid with `*out_no_work_tree` false and error() in git's words. Any thread; never on a jobs
        // worker. A repository is a record of where things are: the same directory opened twice is two handles.
        //
        // **Trust is fixed at open, for the handle's life**: a change of trust is a new handle.
        // - **Untrusted, the default:** every command for it runs with the stops - no lazy fetch and no transport,
        //   safe.bareRepository=explicit, core.fsmonitor=false, no hook, no bundle URI, no mailmap file, PATH's absolute
        //   entries alone - and **the repository's own filter drivers neutralised**: one `git config --show-scope` at
        //   open lists each driver its own config (local or worktree scope, an include among them) defines, and every
        //   command then hands git, for each, the person's own clean, smudge and process where their global or system
        //   config sets one and nothing otherwise, and required=false - so status hashes such a file as stored (it
        //   reads as modified) and a blob with a path comes as stored, and no program the repository names runs. At
        //   most MAXIMUM_FILTER_DRIVERS: past it, or a listing that fails, open fails in words - never a handle that
        //   would run them.
        // - **Trusted:** git runs as the person's own would - its monitor, hooks, filters, lazy fetch, bundle URI and
        //   mailmap - but for safe.bareRepository=explicit and PATH's absolute entries, which stay, and the forms we
        //   parse (`--no-textconv` and the rest), which every command keeps.
        // `create`'s `git version` and open's own `rev-parse` and config listing run with every stop, whatever is asked:
        // trust belongs to a repository open has not yet found.
        struct open_options_t
        {
            bool trusted;
        };
        repository_t open(context_t context, const char *directory, bool *out_no_work_tree = nullptr, bool *refused = nullptr, const open_options_t &options = {});
        // **Closing a repository ends what it still runs** (trust withdrawn is immediate): each request asked of it
        // and not yet taken fails in words - "its repository was closed" - its command killed with its group, its
        // cat-file let go, an answer had but not taken dropped. Nothing started for it answers after. The handle is
        // gone; its requests' handles stay until taken or cancelled, as every failed request's do. **But a whole write**
        // (`unfinished`, below) is waited for, with no bound, before it fails so: a switch or a stash is never left
        // half-way, and only a trusted handle runs one.
        void close(context_t context, repository_t repository);
        bool is_valid(context_t context, repository_t repository);
        // Absolute, as git gives them, without a separator at the end; null for a handle that is not held. Valid until
        // the repository is closed.
        const char *root(context_t context, repository_t repository);             // the work tree's top
        const char *git_directory(context_t context, repository_t repository);    // its own: `.git`, `.git/worktrees/<name>`, `.git/modules/<name>`
        const char *common_directory(context_t context, repository_t repository); // shared by its worktrees: objects, refs, info/exclude
        object_format_t object_format(context_t context, repository_t repository);
        uint32_t object_name_length(context_t context, repository_t repository); // 40 or 64; 0 for a handle that is not held
        bool trusted(context_t context, repository_t repository);                // as open fixed it; false for a handle that is not held
        // **What the stops turned off that this repository's own config names** (local or worktree scope), read by
        // open's listing - so an app says "limited" only where something was: a filter driver neutralised, a monitor
        // set, a partial clone's lazy fetch. 0 for a trusted handle and for one that is not held.
        constexpr uint32_t STOPPED_FILTERS = 1u << 0;    // a filter driver of its own (git-crypt, its own LFS): files it filters read as stored
        constexpr uint32_t STOPPED_FSMONITOR = 1u << 1;  // core.fsmonitor: status walks the tree itself
        constexpr uint32_t STOPPED_LAZY_FETCH = 1u << 2; // extensions.partialClone: an object not fetched is missing, never fetched
        uint32_t stopped(context_t context, repository_t repository);

        // ---- requests: what a repository is asked, answered while the app goes on ----
        //
        // **A request is a command started, polled and taken.** It runs on the context's process thread; its output is
        // gathered as it comes and, once the command has ended, parsed - on a worker of the description's jobs context,
        // or by `take` on the thread that calls it when none is named - into a result made with the context's allocator.
        // Each frame the app asks `done` (a command's bytes and its end wake the loop, as the parse's end does) and
        // `take`s the answer once; `wait` blocks, for tools and tests. Any thread; `wait` and `cancel` never on a jobs
        // worker.
        //
        //     git::request_t asked = git::status(git, repository);
        //     ... each frame:
        //     if (git::done(git, asked))
        //     {
        //         git::status_t status = {};
        //         if (git::take(git, asked, &status)) { ... status.entries ... }  // else error() says why
        //         git::close(&status);
        //     }
        struct request_t
        {
            handle_t handle;
        };
        constexpr uint32_t MAXIMUM_REQUESTS = 256; // per context, running or answered and not yet taken

        bool done(context_t context, request_t request);                    // never blocks: its answer can be taken (or its failure)
        bool wait(context_t context, request_t request, float64_t seconds); // until done or the seconds pass; blocks
        // Let go unanswered: its command killed, its answer dropped - but a whole write's command (`unfinished`, below),
        // which runs on to its end with its answer dropped. The handle is gone either way.
        void cancel(context_t context, request_t request);

        // ---- status: `git status --porcelain=v2 -z` ----

        // What happened to a path on one side: the index against HEAD (staged), the work tree against the index
        // (unstaged). git's letters, `.` for unchanged.
        enum class change_t : uint32_t
        {
            unchanged = 0, // .
            modified,      // M
            type_changed,  // T: a file become a link, or a link a file
            added,         // A
            deleted,       // D
            renamed,       // R
            copied,        // C
            unmerged,      // U: this side of a conflict is unmerged
        };

        enum class entry_kind_t : uint32_t
        {
            changed = 0, // tracked and changed ("1")
            renamed,     // renamed or copied, and maybe changed too ("2"): `original_path` is where it came from
            unmerged,    // a conflict ("u"): its three stages
            untracked,   // "?"
            ignored,     // "!": status() never asks for these, and the parser reads them
        };

        struct status_entry_t
        {
            entry_kind_t kind;
            change_t staged;   // X: the index against HEAD
            change_t unstaged; // Y: the work tree against the index
            // A submodule's own state, from its "S<c><m><u>" field: its commit moved, its tracked files changed, files
            // untracked in it.
            bool submodule;
            bool submodule_commit_changed, submodule_tracked_changes, submodule_untracked_changes;
            // Changed and renamed: [0] HEAD's, [1] the index's; unmerged: stages 1 (the base), 2 (ours) and 3 (theirs).
            // A mode is the octal's value (0100644, 0120000 for a link, 0160000 for a submodule); an object name is hex
            // at the repository's length. Untracked and ignored have none.
            uint32_t modes[3];
            string_t objects[3];
            uint32_t mode_worktree;
            bool copied;    // renamed: a copy, not a rename
            uint32_t score; // renamed: the similarity, 0 to 100
            string_t path;  // bytes as git gives them, repository-relative with '/'
            string_t original_path;
        };

        // **The operation in progress** - what left a repository between two states, and what its abort, continue and skip
        // act on. git says it in no machine-readable form - `--porcelain=v2` leaves it out, and the long form says it in
        // the person's language - so it is read as git's own status reads it (wt-status.c, wt_status_get_state), from the
        // worktree's own git directory (`git_directory`), in its order: MERGE_HEAD a merge; `rebase-merge/` a rebase,
        // `rebase-apply/` one (`rebasing`) or `git am` (`applying`); CHERRY_PICK_HEAD, REVERT_HEAD; else `sequencer/todo`'s
        // first command, a sequence between two steps. REBASE_HEAD outlives a finished rebase and is never the state. A
        // stash applied with conflicts leaves none: `none`, with status's unmerged entries.
        //
        // **Every file is a stranger's** - the git directory is wherever a `.git` says - so each is read through no link,
        // a regular file alone and bounded (filesystem::read_beneath), and held to its form before it is answered: an
        // object name hex at the repository's length, a count digits within UINT32_MAX, a ref name escaped (control bytes
        // as \xNN) and cut at OPERATION_NAME_BYTES. **Presence decides the state** - a FIFO or a folder at MERGE_HEAD is a
        // merge - and a file not of its form answers by its presence alone, its value left empty.
        enum class operation_t : uint32_t
        {
            none = 0,
            merge,
            rebase,
            cherry_pick,
            revert,
            apply_mailbox, // git am
        };
        constexpr uint32_t OPERATION_NAME_BYTES = 512; // head_name's room, escaped, its zero included
        struct operation_state_t                       // a value: nothing owned
        {
            operation_t operation;
            bool in_merge;                        // a rebase stopped inside one of its merges (MERGE_HEAD beside rebase-merge/)
            uint32_t step, steps;                 // a rebase's or am's: "2 of 5" - rebase-merge's msgnum and end, rebase-apply's next and last; 0 = not said
            char incoming[65];                    // MERGE_HEAD's first object name, CHERRY_PICK_HEAD's, REVERT_HEAD's, or REBASE_HEAD's while a rebase
                                                  // stands; empty where not of its form or between a sequence's steps
            char onto[65];                        // a rebase's: the object name it replays onto
            char head_name[OPERATION_NAME_BYTES]; // a rebase's: the branch it moves (refs/heads/topic), escaped; empty when detached
        };

        struct status_t
        {
            string_t commit;   // HEAD's object name; empty in a repository with no commit yet
            string_t branch;   // the branch checked out ("main"); empty when HEAD is detached
            string_t upstream; // its upstream ("origin/main"); empty when it has none
            bool initial;      // no commit yet
            bool detached;
            bool ahead_behind; // an upstream that is present: `ahead` and `behind` are known
            uint32_t ahead, behind;
            uint32_t stashes;
            status_entry_t *entries; // in git's order, which it leaves undefined
            uint32_t entry_count;
            // Owned: the command's output, which every string_t above points into, and the entries.
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
            uint32_t _entry_capacity;
            // The operation in progress, read from the git directory's files just after git's status ended (above, "the
            // operation in progress"): the moment's, with the entries' unmerged ones.
            operation_state_t operation;
        };

        // What status says of files git does not track (`--untracked-files`): every file (`all`), a folder holding only
        // untracked files as the one entry `dir/` (`normal`: bounded by folders, not files - a `node_modules` not ignored
        // is one entry), or none.
        enum class untracked_t : uint32_t
        {
            all = 0,
            normal,
            none,
        };

        // **The repository's status**: `git status --porcelain=v2 -z --branch --show-stash --untracked-files=<untracked>`,
        // read-only (no optional lock: the index is never written behind the person's own git), kept to `path` when one
        // is given - repository-relative with '/', bytes as git gives them, **matched literally** (`--literal-pathspecs`:
        // `d*` is the name `d*`, never a pattern): a folder and everything under it, or one file. A member that is a
        // folder inside a larger repository asks its own, so the answer is its files alone and the output bound is
        // spent on them. The branch line and its counts are the repository's whatever the path. Invalid + error() for a
        // path holding a zero byte (no argument carries one), when it cannot be started, or MAXIMUM_REQUESTS are out.
        request_t status(context_t context, repository_t repository, string_t path = {}, untracked_t untracked = untracked_t::all, bool *refused = nullptr);
        // The answer, once `done`: false + error() while it runs, for a command that failed - in git's own first line -
        // and for an answer that is not porcelain v2. The request is let go but while it runs.
        bool take(context_t context, request_t request, status_t *status, bool *refused = nullptr);
        void close(status_t *status);

        // ---- blobs: an object's bytes by its name ----
        //
        // **As stored, through one long-lived `git cat-file --batch-command` a repository**, started at its first blob
        // and asked `contents <name>` for each: one process for every blob the repository is asked, where a `git show`
        // a file costs a process each. Answers come in the order asked, and are framed by the thread that polls -
        // `done`, `wait`, `take` - under the context's lock, a few MiB a call at most while git waits on the pipe; no
        // job. A child that dies, or says nothing for `command_seconds` while asked (process::set_stall_limit), fails what
        // was asked of it in words, and the next blob starts another. A blob past the description's `blob_bytes` fails
        // naming its size and is never read: its child is let go, and what was asked behind it is asked again of a new
        // one. A cancelled blob is still read through while its repository is open, and dropped - the answers behind it depend
        // on it; closing the repository ends its cat-file at once. The bytes are
        // the object's own: no end-of-line conversion, no smudge filter; a replace ref is honoured, as by every git
        // command.
        //
        // **As checkout would write it, with a path**: `git cat-file --filters --path=<path> <name>`, run once - the
        // end-of-line conversion (core.autocrlf, the `text` and `eol` attributes) and the smudge filters (git-lfs among
        // them) of `path`'s attributes in the work tree as it is now. What an editor's gutter compares the person's
        // buffer against. A process a blob: about ten milliseconds, never per keystroke. Not through the long-lived
        // child, which cannot: git frames a converted answer by the size before conversion. A missing object fails in
        // git's words there, as git says it only on its error stream, which is never parsed.

        struct blob_t
        {
            bool missing;         // no object of that name in the repository: an answer, not a failure - asked without a path
            string_t object_name; // as asked, a zero after it: a name handed to a C call (`%s`, a path) is one
            string_t bytes;       // the blob's bytes, a zero after them; one allocation, however large
            // Owned: the name and the bytes.
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
        };

        // **A blob's bytes**, by its full name at the repository's length (40 or 64 hexadecimal digits, either case);
        // with a `path` (repository-relative, bytes as git gives them), as checkout would write them there. Invalid +
        // error() for a name of another length or with another character - nothing else is ever written to git - when
        // git cannot be started, or MAXIMUM_REQUESTS are out. The answer fails in words for an object that is not a
        // blob (a tree; a commit, which a submodule's entry names), one past `blob_bytes`, and a child that died.
        request_t blob(context_t context, repository_t repository, string_t object_name, string_t path = {}, bool *refused = nullptr);
        bool take(context_t context, request_t request, blob_t *blob, bool *refused = nullptr);
        void close(blob_t *blob);

        // ---- entries: what a revision's tree or the index holds at a path ----

        struct entry_t
        {
            bool missing;    // nothing at that path: an answer, not a failure
            bool conflicted; // the index holds the path's conflict: [0], [1] and [2] are stages 1 (the base), 2 (ours)
                             // and 3 (theirs), a stage the conflict lacks with mode 0 and no name
            // [0] the revision's, or the index's stage 0. A mode is the octal's value: 0100644, 0100755, 0120000 a
            // link, 0160000 a submodule's commit, 040000 a directory (a revision's only - the index holds files).
            uint32_t modes[3];
            string_t objects[3];
            // Owned: the command's output, which the names point into.
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
        };

        // **What is at `path`** - repository-relative with '/', bytes as git gives them, matched literally (no
        // wildcard) - in `revision`'s tree (`ls-tree`). The revision is anything git names one by ("HEAD", a branch, an
        // object name); **HEAD before the first commit** - a repository just made - answers `missing`, nothing logged,
        // and a name it cannot resolve otherwise fails in git's words. Invalid + error() for an empty revision:
        // **the index's entry is `index_entry`'s** (`ls-files -s`), so a status's commit - empty before the first commit -
        // is never the index by accident. Both are string_t, so what an answer holds is asked with as it is:
        // `entry(git, repository, string("HEAD"), status.entries[0].path)`. A file at a revision is an entry and then its
        // blob.
        request_t entry(context_t context, repository_t repository, string_t revision, string_t path, bool *refused = nullptr);
        request_t index_entry(context_t context, repository_t repository, string_t path, bool *refused = nullptr); // ... in the index: its stages where it is in conflict
        bool take(context_t context, request_t request, entry_t *entry, bool *refused = nullptr);
        void close(entry_t *entry);

        // ---- changes: what differs between two revisions, or a revision and the index ----

        constexpr uint32_t RENAME_LIMIT = 1000; // inexact renames are looked for among at most this many files a side (git's own default, pinned)

        struct change_entry_t
        {
            change_t change;        // modified, added, deleted, renamed, copied, type_changed or unmerged
            uint32_t score;         // renamed: the similarity, 0 to 100
            uint32_t modes[2];      // the `from` side's and the `to` side's; 0 on a side the path is not on
            string_t objects[2];    // the same; empty on a side the path is not on (and both of an unmerged path)
            string_t path;          // on the `to` side - or the `from` side's, for a deletion
            string_t original_path; // renamed: where it came from
        };

        struct changes_t
        {
            change_entry_t *entries; // in git's order: by path
            uint32_t entry_count;
            bool more; // commit_changes': past COMMIT_CHANGES_MAXIMUM entries, or git's output cut at COMMAND_OUTPUT_BYTES - the rest left out; `changes` never sets it
            // Owned: the command's output, which every string_t above points into, and the entries.
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
            uint32_t _entry_capacity;
        };

        // **What differs** from revision `from` to revision `to` (`git diff-tree -r -z -M`), or to the
        // index for an empty `to` (`diff-index --cached`) - read from the trees and the index alone,
        // never the work tree, whose changes are status's: a raw diff against the work tree reports a
        // file whose stat moved and whose bytes did not as modified, which status, refreshing in memory,
        // does not. Renames found (`-M`, `RENAME_LIMIT` pinned against `diff.renameLimit`); past the
        // limit they come as an addition and a deletion, as git gives them. A `path` (literal, as an
        // entry's) keeps it to that file or directory. A submodule the project tells git to ignore
        // (`submodule.<name>.ignore`) is left out, as the person's own `git diff` leaves it. Invalid +
        // error() for an empty `from`, when git cannot be started, or MAXIMUM_REQUESTS are out; a
        // revision git cannot resolve fails in git's words - but `from` "HEAD" before the first commit, which
        // compares from the empty tree: every file of `to` (the index's, or the revision's) added.
        request_t changes(context_t context, repository_t repository, string_t from, string_t to, string_t path = {}, bool *refused = nullptr);
        bool take(context_t context, request_t request, changes_t *changes, bool *refused = nullptr);
        void close(changes_t *changes);

        constexpr uint32_t COMMIT_CHANGES_MAXIMUM = 10000; // a commit's files answered at most: past it, `more`

        // **A commit's own files** - what a history shows for the commit lit - `changes`' own diff-tree (`-r -z -M`,
        // RENAME_LIMIT pinned) from `parent` to `commit`: each with its letter, renamed and copied with where it came from.
        // **Both are object names** (the repository's length, hexadecimal), checked before either is an argument - a
        // log's `name` and `parents[0]`: **a merge answers against its first parent**, as `git show --first-parent`
        // does; combined diffs are left out. **An empty `parent` is a root commit's**: compared from the empty tree in
        // the repository's object format. A commit touching more files is answered in part, never failed whole: past
        // COMMIT_CHANGES_MAXIMUM entries, or git's output cut at COMMAND_OUTPUT_BYTES after its last whole record, the
        // rest are left out and `more` says so. A read, for any handle. Invalid + error() for a name that is not one,
        // when git cannot be started, or MAXIMUM_REQUESTS are out. Taken and closed as `changes`.
        request_t commit_changes(context_t context, repository_t repository, string_t commit, string_t parent, bool *refused = nullptr);

        // ---- blame: which commit each line came from ----

        constexpr uint32_t BLAME_MOVES = 1u << 0;  // -M: lines moved or copied within the file blamed on where they came from
        constexpr uint32_t BLAME_COPIES = 1u << 1; // -C -C: ... and from the other files of the commit that changed or made the file

        // A commit some lines came from: one entry within a part, however many of its ranges cite it.
        struct blame_commit_t
        {
            string_t object_name;         // at the repository's length
            bool uncommitted;             // the contents' own lines, in no commit yet: every other field empty
            string_t author, author_mail; // the mail in its angle brackets, as git gives it; .mailmap applied
            int64_t author_time;          // seconds since the epoch
            int32_t author_zone;          // minutes east of UTC
            string_t committer, committer_mail;
            int64_t committer_time;
            int32_t committer_zone;
            string_t summary; // the first line of its message
            uint32_t unread;  // LOG_UNREAD_AUTHOR_DATE, LOG_UNREAD_COMMITTER_DATE (the log's bits): a date git stored and none can
                              // read - empty, past int64, a zone past DATE_ZONE_MINUTES - its time and zone 0, never a failure
        };

        // Lines of the blamed text from one commit.
        struct blame_range_t
        {
            uint32_t line;        // the first, 0-based, in the text blamed
            uint32_t count;       // how many
            uint32_t source_line; // where the first was, 0-based, in `path` at that commit
            uint32_t commit;      // its index in the part's `commits`
            string_t path;        // the file's path at that commit - its old name, before a rename - unquoted bytes
            string_t previous;    // the commit before it that touched these lines, and its path there; empty for none
            string_t previous_path;
        };

        struct blame_t
        {
            bool missing; // HEAD has no commit yet - a repository just made: nothing to blame, an answer
            blame_commit_t *commits;
            uint32_t commit_count;
            blame_range_t *ranges; // in the order git found them - the most recent commits' first - not by line
            uint32_t range_count;
            // Owned: one allocation holding the two arrays and every string they point to.
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
        };

        // **Which commit each line of `path` came from** (`git blame --incremental`): of `revision`'s version - an
        // object name at the repository's length (a status's commit, a log entry's), empty for HEAD - or, with
        // `contents`, of those bytes as if they were the file on top of it: the buffer's version, or the index's.
        // **Contents are the work-tree form** - what save_code would write: the buffer itself for UTF-8, encoded for a
        // UTF-16 working-tree-encoding - which git cleans by the path's attributes as it would the file (CRLF to LF);
        // the index's version is its blob as checkout writes it (`blob` with a path). Lines in no commit come as
        // `uncommitted`. Never the work tree's file itself: blame with neither reads the disk, which is not what the
        // person sees. A file renamed across history is followed; `flags` add moved and copied lines (BLAME_MOVES,
        // BLAME_COPIES), off as in git. The work tree's .mailmap applies, the project's word; no textconv program runs,
        // and neither mailmap.file nor blame.ignoreRevsFile is read - the ignored revisions to come back
        // in, read safely, in (101 q3).
        //
        // **Streamed**: git finds the most recent commits' lines first, and `take_part` hands over what has been read
        // since the last part while the request runs - a gutter fills as it comes - each part whole by itself, its
        // ranges' commits in it. `take` gives the rest once `done`. Invalid + error() for a revision that is no object
        // name, an empty path, when git cannot be started, or MAXIMUM_REQUESTS are out; a path not in the revision
        // fails in git's words. At HEAD before the first commit it answers `missing`.
        //
        // **A range of lines** - the current line's blame - is `line_count` lines from `first_line` (0-based, as a range's
        // `line`): `git blame -L <first + 1>,+<count>`, from numbers the library formats itself, so git blames those lines
        // alone and stops once they are found, never the whole file's history. `line_count` 0 is the whole file, and then
        // `first_line` must be 0 too (invalid + error() otherwise); a range past `UINT32_MAX` is refused. **A range that
        // starts past the file's end is git's answer, in its words** ("has only N lines"): a failure, never a hang. Lines
        // in the answer are the file's own numbers, as without a range.
        request_t blame(context_t context, repository_t repository, string_t path, string_t revision = {}, string_t contents = {}, uint32_t flags = 0, uint32_t first_line = 0,
                        uint32_t line_count = 0, bool *refused = nullptr);
        bool take_part(context_t context, request_t request, blame_t *blame, bool *refused = nullptr); // false + error() for a request failed or of another kind; an empty part while nothing new has come
        bool take(context_t context, request_t request, blame_t *blame, bool *refused = nullptr);
        void close(blame_t *blame);

        // ---- log: the commits that led here ----

        constexpr uint32_t LOG_FOLLOW = 1u << 0;          // a file's history across its renames (--follow): `path` must be one file
        constexpr uint32_t LOG_TOPOLOGICAL = 1u << 1;     // no parent shown before all its children (--topo-order): what a graph draws
        constexpr uint32_t LOG_ALL_REFS = 1u << 2;        // from every ref (--all), not `revision`: a graph of the repository - its pages
                                                          // pinned to one moment by `log_from` instead (below)
        constexpr uint32_t LOG_SUBJECTS = 1u << 3;        // a page's commits without their bodies (`body` empty): a history's rows,
                                                          // each body asked on its own - `log(name, {}, 0, 1)` - when its commit is shown
        constexpr uint32_t LOG_REVISIONS_MAXIMUM = 10000; // log_from's revisions, at most

        // **Every stranger's field cut and counted**: a commit's text kept to these as it comes - the rest let go before
        // more is read, never held - with its bit in `log_commit_t::cut`, and the subject's and body's whole lengths said.
        // A cut never splits a UTF-8 sequence. So no commit holds more than their sum, and one past the stream's bound
        // (COMMAND_OUTPUT_BYTES) is still read, where it once held the stream still.
        constexpr uint32_t LOG_NAME_BYTES = 256;       // an author's or a committer's name, or a mail
        constexpr uint32_t LOG_SUBJECT_BYTES = 1024;   // the subject
        constexpr uint32_t LOG_BODY_BYTES = 64u << 10; // the body
        constexpr uint32_t LOG_PARENTS_MAXIMUM = 64;   // a merge's parents: an octopus past it keeps its first 64, cut
        constexpr uint32_t LOG_PART_COMMITS = 512;     // a part's commits (take_part): the rest wait for the next part
        constexpr uint32_t LOG_CUT_AUTHOR = 1u << 0;   // `log_commit_t::cut`'s bits: the field kept to its bound
        constexpr uint32_t LOG_CUT_AUTHOR_MAIL = 1u << 1;
        constexpr uint32_t LOG_CUT_COMMITTER = 1u << 2;
        constexpr uint32_t LOG_CUT_COMMITTER_MAIL = 1u << 3;
        constexpr uint32_t LOG_CUT_SUBJECT = 1u << 4;
        constexpr uint32_t LOG_CUT_BODY = 1u << 5;
        constexpr uint32_t LOG_CUT_PARENTS = 1u << 6; // more than LOG_PARENTS_MAXIMUM: a graph's row for it is `cut`
        // **A date git stored and none can read is unknown, never a failure**: a stranger's commit can store a time git
        // cannot parse, one past int64, or a zone of any digits (hash-object --literally; shown on 2.50.1). Its time and
        // zone are then 0 and its bit set - a history one pushed commit could break is no history.
        constexpr uint32_t LOG_UNREAD_AUTHOR_DATE = 1u << 7;
        constexpr uint32_t LOG_UNREAD_COMMITTER_DATE = 1u << 8;
        // A zone read, at most this far from UTC: +14:00 is the farthest any place keeps (Kiribati's Line Islands), -12:00
        // the farthest west. Past it a date is unknown, never a wrong zone.
        constexpr int32_t DATE_ZONE_MINUTES = 14 * 60;

        struct log_commit_t
        {
            string_t object_name;
            string_t *parents; // none for a root, two or more for a merge
            uint32_t parent_count;
            string_t author, author_mail; // .mailmap applied; the mail without its angle brackets
            int64_t author_time;          // seconds since the epoch
            string_t committer, committer_mail;
            int64_t committer_time;
            string_t subject;                    // the message's first paragraph, as one line
            string_t body;                       // the rest, newlines and all; empty with LOG_SUBJECTS
            uint32_t cut;                        // LOG_CUT_*: which fields were kept to their bound; LOG_UNREAD_*: which dates are unknown
            uint64_t subject_bytes, body_bytes;  // the subject's and the body's whole lengths, the cut part counted
            int32_t author_zone, committer_zone; // minutes east of UTC, as the commit was made; 0 with its date unread
        };

        struct log_t
        {
            log_commit_t *commits; // in git's order: newest first, or topological
            uint32_t commit_count;
            // Owned: one allocation holding the commits, their parents and every string.
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
        };

        // **The commits that led to `revision`** (`git log`): an object name at the repository's length, empty for
        // HEAD - or from every ref with LOG_ALL_REFS - kept to `path` (literal) when there is one, `skip` of them passed
        // over and at most `count` (0: all). **A path's history is git's simplified one** - the commits that changed it,
        // their `parents` rewritten to the nearest such commits (`--parents`, as `log --graph -- path`), so a graph of it
        // joins; `--full-history` is not asked. A followed one (LOG_FOLLOW) keeps git's real parents - git simplifies
        // nothing under --follow - so its graph does not join: an app shows a followed history as a list. **Pages are
        // asked from one tip**: the first page's revision resolved to its object name and passed again with a larger
        // `skip`, so a ref moving between pages cannot skew them. A file's
        // history across renames is LOG_FOLLOW, git's own heuristic - one path, and a rename inside a merge can be
        // missed; asked whole, as git's --follow with --skip answers nothing (shown); without it, never followed,
        // whatever log.follow says (`--no-follow`). Subjects and bodies come as
        // UTF-8 (`--encoding=UTF-8`, over i18n.logOutputEncoding) and no signature check is ever printed among them
        // (`--no-show-signature`, over log.showSignature); authors through the work tree's .mailmap, the project's word
        // (a mailmap.file is not read).
        //
        // **Streamed**, as blame is - `take_part` hands over the commits read since the last part, at most
        // LOG_PART_COMMITS, each part whole by itself, `take` the rest once `done`, however many - and **held only as far
        // as it is unread**: a part's bytes are let go when it is taken, and past a bound git waits for the app to take
        // parts. Each commit's fields are cut to their bounds as they come (LOG_NAME_BYTES and the rest). Its limit is silence, not time
        // (process::set_stall_limit at `command_seconds`): a long history runs as long as its bytes come. Invalid +
        // error() for a revision that is no object name, LOG_FOLLOW without a path, a path with a zero byte, when git
        // cannot be started, or MAXIMUM_REQUESTS are out. HEAD's before the first commit is empty, an answer.
        request_t log(context_t context, repository_t repository, string_t revision = {}, string_t path = {}, uint32_t skip = 0, uint32_t count = 0, uint32_t flags = 0, bool *refused = nullptr);
        // **The commits that led to several revisions at once** - `git log ... --stdin`, the revisions on git's input, so no
        // count of them meets the argument limit - each an object name at the repository's length (never free text), at
        // most LOG_REVISIONS_MAXIMUM, answered as `log`'s is (parts, take). **What pins a graph of the whole repository**:
        // LOG_ALL_REFS asks `--all` afresh at every page, so a branch moved between two pages (a fetch, a commit in a
        // terminal) skews the later ones, and `graph_rows`' carried state no longer matches them. An app instead takes
        // every ref's object name from `refs` and HEAD's from status - what `--all` walks: the refs in refs/ along with
        // HEAD - passes that same list for every page, and starts again from zero (state and list) after a refresh.
        // Invalid + error() for no revision, more than LOG_REVISIONS_MAXIMUM, one not of its form, LOG_ALL_REFS or
        // LOG_FOLLOW (one file's history follows from one revision: `log`'s).
        request_t log_from(context_t context, repository_t repository, const string_t *revisions, uint32_t revision_count, string_t path = {}, uint32_t skip = 0, uint32_t count = 0, uint32_t flags = 0,
                           bool *refused = nullptr);
        bool take_part(context_t context, request_t request, log_t *log, bool *refused = nullptr);
        bool take(context_t context, request_t request, log_t *log, bool *refused = nullptr);
        void close(log_t *log);

        // ---- the graph: which lane each commit of a log sits in ----
        //
        // **A pure rule over `log_commit_t::parents`**, page by page - git's own graph.c in kind: a commit sits in the
        // leftmost lane waiting for it (every other lane waiting for it ends there, so two children meet in it), else in
        // the leftmost free lane or a new one (a `tip`); its first parent keeps its lane, so a branch's line stays
        // straight; each other parent goes to a lane already waiting for it, else to a free or a new one; a root frees its
        // lane, and free lanes at the right edge are dropped. Ask the log with LOG_TOPOLOGICAL - no parent before all its
        // children - and carry the state from one page into the next from the same tip, in the same order.
        //
        // **At most GRAPH_COLUMNS lanes**, a row's lanes one uint64_t's bits, nothing allocated. A parent that would need
        // a lane past them gets none: its row is `cut` (an app draws a stub), and when that parent comes no lane waits
        // for it, so it is a `tip` in a lane of its own - the edge said to be cut, never drawn to a wrong lane. A tip
        // with every lane in use sits past the edge: `column` GRAPH_COLUMNS, its own edges cut. An octopus whose parents
        // past LOG_PARENTS_MAXIMUM the log let go (LOG_CUT_PARENTS) is `cut` too: those parents come as tips.
        constexpr uint32_t GRAPH_COLUMNS = 64;
        // **The lanes open between two rows**: each the object name of the commit it waits for, "" for a free lane - a
        // value, every byte of a free lane and past a name's end zero, so an app may copy it and compare it with memcmp.
        struct graph_state_t
        {
            char waiting[GRAPH_COLUMNS][65];
            uint32_t lane_count; // lanes 0 to lane_count - 1 in use or free; none past it
        };
        // One commit's row: its lane, and its edges as lane bits - none past the lanes in use.
        struct graph_row_t
        {
            uint32_t column;  // the commit's lane; GRAPH_COLUMNS when every lane was in use (past the edge)
            uint64_t above;   // lanes open above the row
            uint64_t into;    // ... that end in this commit: its children's edges
            uint64_t through; // ... that pass the row untouched
            uint64_t below;   // lanes open below the row
            uint64_t parents; // lanes its parents take below: the first parent's is `column` unless a lane waited for it
            bool cut;         // a parent got no lane, or the log let it go (LOG_CUT_PARENTS): its edge is a stub, and that parent will come as a `tip`
            bool tip;         // no lane waited for it: a branch's head, or a cut parent arriving
        };
        // **The rows of one page**: `commits` in the log's order, `state` carried in from the page before ({} for the
        // first) and out to the next; one row per commit into `out`. **All or none**: false + error(), nothing written and
        // `state` as it was, for `capacity` below `count`, an object name or a parent's not hex at `name_length` (40 or
        // 64), or null arrays with a count. Pure, any thread; O(GRAPH_COLUMNS) a parent.
        bool graph_rows(const log_commit_t *commits, uint32_t count, uint32_t name_length, graph_state_t *state, graph_row_t *out, uint32_t capacity);

        // ---- refs: branches, remotes' branches and tags ----

        constexpr uint32_t REFS_TRACK = 1u << 0; // each branch's ahead and behind its upstream: a walk a branch, so asked for when shown

        enum class ref_kind_t : uint32_t
        {
            branch = 0, // refs/heads/
            remote,     // refs/remotes/
            tag,        // refs/tags/
        };

        struct ref_t
        {
            string_t name; // the full name: refs/heads/main
            ref_kind_t kind;
            string_t object_name;   // what it points at: for an annotated tag, the tag object
            string_t object_type;   // "commit", "tag", ...
            string_t peeled;        // an annotated tag's commit (`^{}`); empty otherwise
            string_t symbolic;      // what a symbolic ref names (refs/remotes/origin/HEAD -> refs/remotes/origin/main)
            bool head;              // the branch checked out here
            string_t upstream;      // a branch's upstream, full name; empty for none
            bool tracked;           // REFS_TRACK asked and an upstream there: `ahead` and `behind` are known
            bool gone;              // an upstream named that no longer exists
            uint32_t ahead, behind; // commits on this side only, and on the upstream's only
            string_t subject;       // the first line of its commit's message, or an annotated tag's own
        };

        struct refs_t
        {
            ref_t *refs; // by name
            uint32_t ref_count;
            // Owned: the command's output, which every string points into, and the refs.
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
            uint32_t _ref_capacity;
        };

        // **The repository's branches, remotes' branches and tags** (`git for-each-ref`), annotated tags peeled, the
        // branch checked out marked. With REFS_TRACK, each branch's ahead and behind its upstream - read from
        // for-each-ref's `%(upstream:track)`, which is never translated (ref-filter.c's English defaults: only `git
        // branch` and `git tag` ask for translated ones, docs/git.md says where) and is read strictly: anything else
        // fails in words. Invalid + error() when git cannot be started, or MAXIMUM_REQUESTS are out.
        request_t refs(context_t context, repository_t repository, uint32_t flags = 0, bool *refused = nullptr);
        bool take(context_t context, request_t request, refs_t *refs, bool *refused = nullptr);
        void close(refs_t *refs);

        // ---- worktrees: listed, added and removed ----

        constexpr uint32_t WORKTREE_DETACH = 1u << 0; // add: at `commit`, on no branch
        constexpr uint32_t WORKTREE_FORCE = 1u << 1;  // remove: with modified or untracked files - on the person's word only

        struct worktree_t
        {
            string_t path;   // absolute, as git gives it
            string_t head;   // its HEAD's commit; empty for a bare repository
            string_t branch; // refs/heads/<name>; empty when detached or bare
            bool detached;
            bool bare;
            bool locked;                             // `worktree lock`: never removed here
            bool prunable;                           // its directory or its git directory gone: `git worktree prune` would let it go
            string_t locked_reason, prunable_reason; // any bytes, as git gives them; empty for none
        };

        struct worktrees_t
        {
            worktree_t *worktrees; // the main one first
            uint32_t worktree_count;
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
            uint32_t _worktree_capacity;
        };

        // **The repository's worktrees** (`git worktree list --porcelain -z`).
        request_t worktrees(context_t context, repository_t repository, bool *refused = nullptr);
        bool take(context_t context, request_t request, worktrees_t *worktrees, bool *refused = nullptr);
        void close(worktrees_t *worktrees);

        // **A worktree added at `path`** (absolute, or relative to the repository's root) - a WRITE, the scope's one
        // kind with remove: on `branch`, which must exist (refs/heads/<branch>, checked first: git would otherwise
        // create one from a remote's branch of that name, and neither --no-guess-remote nor --no-track stops it - the
        // branch deleted between the check and the add is a window the library cannot close); or on `new_branch`,
        // made at `commit`; or with WORKTREE_DETACH at `commit` - an object name, empty for HEAD. git refuses in words
        // and leaves nothing: a branch checked out elsewhere, a new branch's name taken, a path that is there and not
        // empty. The project's post-checkout hook runs, as in their own git, its input nothing. **A whole write**
        // (`unfinished`, below): no time limit - a large checkout takes the time it takes - and never killed, since one
        // killed half-way would leave a half worktree: `cancel` lets its answer go and git finish, `close` and
        // `destroy` wait. Only a crash of the app itself can leave one half-made, and `git worktree prune` clears that
        // (its directory, its `initializing` lock); the library never deletes anything itself. `take` with no result:
        // true, or false + git's words.
        request_t worktree_add(context_t context, repository_t repository, string_t path, string_t branch, string_t new_branch = {}, string_t commit = {}, uint32_t flags = 0, bool *refused = nullptr);
        // **A worktree removed**: refused in git's words with modified or untracked files, unless WORKTREE_FORCE - the
        // person's word, never the app's guess - and refused when it is locked, whatever the flags. A whole write, as
        // an add is.
        request_t worktree_remove(context_t context, repository_t repository, string_t path, uint32_t flags = 0, bool *refused = nullptr);
        bool take(context_t context, request_t request, bool *refused = nullptr); // a write's end: true, or false + error() in git's words

        // ---- the index: a file's hunks, and what is staged ----
        //
        // **What a view shows** is the blob pair status names - the index's (`objects[1]`) against the work tree for
        // what is not staged, HEAD's (`objects[0]`) against the index's for what is - each with its path, in
        // checkout's form, and `text::diff` between them. **What is staged a hunk at a time** must be said against
        // the index's *stored* bytes, which differ from checkout's under core.autocrlf, an `eol` attribute or a
        // filter: so the hunks come from git itself, as `git add -p` asks them, and go back to `git apply --cached`.
        //
        // **Every write here is refused on an untrusted handle**, in words and with no git started: with its own
        // clean filter neutralised, `add` would store a git-crypt file's plaintext; its hooks would be skipped
        // unseen; its config could name a signing program. The person's trust, then their write - or their own
        // terminal. Each is a **whole write** (`unfinished`, below): no time limit, never killed - `cancel` lets its answer
        // go and git finish, so no `index.lock` is ever left behind - and `take(context, request)` answers true, or
        // false + error() in git's words - the index locked by the person's own git among them.

        enum class side_t : uint32_t
        {
            unstaged = 0, // the work tree against the index: `git diff`
            staged,       // the index against HEAD - the empty tree before the first commit: `git diff --cached`
        };

        // ---- line counts: how many lines each changed file adds and removes ----

        constexpr uint32_t LINE_COUNTS_MAXIMUM = 10000; // files answered at most: past it, `more`

        struct line_count_t
        {
            string_t path;           // on the new side: bytes as git gives them, repository-relative with '/' - a stranger's
            string_t original_path;  // renamed: where it came from; empty otherwise
            uint32_t added, removed; // lines; both 0 for a binary
            bool binary;             // git counts no lines in it ("-" "-")
        };
        struct line_counts_t
        {
            line_count_t *files; // in git's order: by path
            uint32_t file_count;
            bool more; // more than LINE_COUNTS_MAXIMUM changed: the rest are left out
            // Owned: the command's output, which every path points into, and the files.
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
            uint32_t _file_capacity;
        };

        // **Every changed file's added and removed lines, in one ask** - what a Changes page shows beside a file folded
        // shut: `git diff --numstat -z -M`, the work tree against the index (`side_t::unstaged`) or the index against HEAD
        // (`side_t::staged`, `--cached`: the empty tree before the first commit), with every form that would change its
        // counts named by a flag (`--no-ext-diff`, `--no-textconv`: no program the repository names runs). Renames are
        // paired as status pairs them (`-M`, RENAME_LIMIT pinned). A `path` (literal) keeps it to that file or folder.
        // **Each count is held to its form** - digits, at most nine - and a record of any other form fails the answer in
        // words, as does output past COMMAND_OUTPUT_BYTES; past LINE_COUNTS_MAXIMUM files the rest are `more`. A read, for
        // any handle. Invalid + error() for a side that is no enumerator, a path holding a zero byte, when git cannot be
        // started, or MAXIMUM_REQUESTS are out.
        request_t line_counts(context_t context, repository_t repository, side_t side, string_t path = {}, bool *refused = nullptr);
        // **... between two revisions**: `git diff-tree -r --numstat -z -M --end-of-options <from> <to>` - a history's counts
        // beside `commit_changes`, with its rule: **both are object names** (the repository's length, hexadecimal), checked
        // before either is an argument, and **an empty `from` is a root commit's**, counted from the empty tree in the
        // repository's object format. Invalid + error() for a name that is not one; a commit git does not have fails in
        // its words.
        request_t line_counts_between(context_t context, repository_t repository, string_t from, string_t to, string_t path = {}, bool *refused = nullptr);
        bool take(context_t context, request_t request, line_counts_t *counts, bool *refused = nullptr);
        void close(line_counts_t *counts);

        struct hunk_t
        {
            // git's numbers: the first line on each side, 1-based (the line before, when its count is 0), and how
            // many lines each side holds.
            uint32_t old_start, old_count;
            uint32_t new_start, new_count;
            string_t lines; // its lines as git wrote them, after the "@@" line: " ", "-" and "+" lines, an empty line a
                            // blank context's, "\ No newline at end of file" after the line it speaks of - each whole
        };

        struct hunks_t
        {
            side_t side;
            string_t header; // git's lines from "diff --git" to the first hunk, as git wrote them; empty for no change
            hunk_t *hunks;   // in the file's order
            uint32_t hunk_count;
            bool binary; // "Binary files ... differ": no hunks
            // A hunk of it cannot be staged alone - a file new or deleted on this side, a submodule, a conflict, a
            // binary file: the path is staged or unstaged whole, and apply_hunks refuses it. Always, for hunks_between's.
            bool whole_only;
            bool cut; // hunks_between's: git's output passed HUNKS_BETWEEN_BYTES - the hunks after the last whole one left out
            // Owned: the command's output, which every string_t above points into, and the hunks.
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
            uint32_t _hunk_capacity;
        };

        // **One file's hunks on one side**, as git makes them for `add -p`: `git --literal-pathspecs
        // --no-optional-locks diff [--cached] -p`, every setting that would change the form named by its flag (no
        // color, no external diff or textconv, three lines of context and no more between hunks, the `a/` and `b/`
        // prefixes, no renames, the histogram, the indent heuristic, a submodule's one line), then `-- <path>` - one
        // file, matched literally. A read: allowed untrusted, with the stops - so an untrusted file its own filter
        // would clean reads as its work tree's bytes. Invalid + error() for an empty path or one holding a zero byte,
        // when git cannot be started, or MAXIMUM_REQUESTS are out; the answer fails in words when the path names more
        // than one file (a folder).
        request_t hunks(context_t context, repository_t repository, string_t path, side_t side = side_t::unstaged, bool *refused = nullptr);
        bool take(context_t context, request_t request, hunks_t *hunks, bool *refused = nullptr);
        void close(hunks_t *hunks);

        constexpr uint32_t HUNKS_BETWEEN_BYTES = 8u << 20; // git's output read at most: past it, `cut` after the last whole hunk

        // **One file's hunks between two revisions** - a history's lit file, drawn as the Changes page draws `hunks`:
        // `git --literal-pathspecs --no-optional-locks diff-tree -r -p` with `hunks`' every form flag, from `from` to
        // `to`, then `-- <path>`. **Both are object names**, checked before either is an argument; **an empty `from` is
        // a root commit's**, the empty tree in the repository's object format. **A rename** is asked by both its paths:
        // `original_path` given, `-M` (RENAME_LIMIT pinned) pairs them and the answer is the one file's diff from the old
        // name, "rename from" in its header; without it, a renamed file's new path is a whole addition. A binary file is
        // `binary` with no hunks. **Answered in part, never failed whole**: past HUNKS_BETWEEN_BYTES of git's output it
        // is killed and the answer cut after its last whole hunk, `cut` set. **`whole_only` is always set** and `side`
        // means nothing, so no apply door takes a commit's hunks into the index. A read, for any handle. Invalid +
        // error() for a name that is not one, an empty path, a path holding a zero byte, when git cannot be started, or
        // MAXIMUM_REQUESTS are out; the answer fails in words when the paths name more than one file.
        request_t hunks_between(context_t context, repository_t repository, string_t from, string_t to, string_t path, string_t original_path = {}, bool *refused = nullptr);

        // **Paths staged whole**: `git --literal-pathspecs add --pathspec-from-file=- --pathspec-file-nul`, the paths
        // on its input - each repository-relative or a folder, literal - so no count of them meets the argument
        // limit. A deleted file's deletion is staged too; an ignored path is refused in git's words; a conflicted
        // file staged is marked resolved, as in git.
        request_t stage(context_t context, repository_t repository, const string_t *paths, uint32_t path_count, bool *refused = nullptr);
        // **Paths unstaged whole**: `git --literal-pathspecs reset -q --pathspec-from-file=- --pathspec-file-nul` -
        // before the first commit too, where git takes HEAD as the empty tree. A rename is unstaged by both its paths.
        request_t unstage(context_t context, repository_t repository, const string_t *paths, uint32_t path_count, bool *refused = nullptr);
        // **Chosen hunks staged** (an `unstaged` answer's) **or unstaged** (a `staged` answer's): `git apply --cached
        // [--reverse] --whitespace=nowarn --no-ignore-whitespace -`, the patch on its input - the answer's header
        // without its mode lines (a mode is staged whole), then each hunk chosen, its other side's start moved by the
        // hunks left out before it, as `add -p` moves it. `chosen` holds hunk indices, ascending, each once. **The
        // index changed since `hunks` was asked** - the person staged in their terminal meanwhile - and git refuses:
        // "patch failed: <path>:<line>", the index as it was. Invalid + error() for a `whole_only` answer, no hunk chosen, an
        // index past `hunk_count` or out of order.
        request_t apply_hunks(context_t context, repository_t repository, const hunks_t &hunks, const uint32_t *chosen, uint32_t chosen_count, bool *refused = nullptr);
        // A hunk's lines chosen, for apply_lines: `hunk` an index into the answer's hunks; `lines` indices into that hunk's
        // lines as `hunk_t::lines` holds them - split at '\n', 0-based, a "\ No newline" line counted - ascending, each
        // once, each a '-' or a '+' line. A choice with no lines takes nothing from its hunk: the hunk is not in the patch.
        struct line_choice_t
        {
            uint32_t hunk;
            const uint32_t *lines;
            uint32_t line_count;
        };
        // **Chosen lines staged** (an `unstaged` answer's) **or unstaged** (a `staged` answer's): the command and the
        // header apply_hunks uses, each hunk with its lines as chosen and counted again, the side git does not match
        // moved by what every hunk before it no longer changes. What is not chosen:
        // - **staging**, an unchosen '-' stays as context - the line stays in the index - and an unchosen '+' is left out;
        // - **unstaging**, the other way round: an unchosen '+' stays as context - still staged - and an unchosen '-' is
        //   left out.
        // **A '+' staged without the '-' it replaced leaves both lines in the index**: git's own outcome, not a refusal -
        // the person chose an addition. A "\ No newline at end of file" line goes with the line it follows - left out
        // with it, kept with it - and **a choice that would leave one before another line of its side is refused**: the
        // last line's missing newline is staged with that line or not at all. Every '-' and '+' of a hunk chosen is that
        // hunk staged whole, as apply_hunks stages it. Choices ascending by hunk, each hunk once. Invalid + error() in
        // words, no git started: a `whole_only` or binary answer, no line chosen at all, a hunk or a line past the
        // answer's, out of order or twice, a context or "\" line chosen, the newline's rule; an untrusted handle, as every
        // write. The index changed since `hunks` was asked: git's "patch failed: <path>:<line>", the index as it was.
        request_t apply_lines(context_t context, repository_t repository, const hunks_t &hunks, const line_choice_t *choices, uint32_t choice_count, bool *refused = nullptr);

        // **What is staged, committed**: `git commit --file=- --untracked-files=no`, `message` on its input as the
        // person typed it - git's own cleanup for a message from a file (`whitespace`, or commit.cleanup's), so a `#`
        // line stays. The author and committer are git's own (user.name and user.email, its environment), and so is
        // signing (commit.gpgSign). The project's hooks run - pre-commit, prepare-commit-msg, commit-msg,
        // post-commit - as in their own git; a hook that refuses is said in its own first line. Refused in git's words:
        // an empty message ("Aborting commit due to empty commit message"), no identity, `index.lock` held - and
        // **nothing staged**, which git says on its output after the status it shows, not on its error stream: the
        // output's last line is the answer's words ("nothing to commit", "no changes added to commit"). Invalid +
        // error() for a message holding a zero byte, or an untrusted handle. The new commit is status's to say.
        request_t commit(context_t context, repository_t repository, string_t message, bool *refused = nullptr);

        // ---- branches and the stash: the work tree's own writes ----
        //
        // **A whole write** - every write this library makes: stage, unstage, apply_hunks, apply_lines, commit,
        // create_branch, switch_to, stash_push, stash_apply, worktree_add, worktree_remove - takes a lock file and
        // renames it into place, a switch, a stash or a worktree changing files in steps besides. **A read takes no
        // lock** (every one passes `--no-optional-locks`), so a read is still killed when let go. Killed half-way - and a kill is SIGKILL to the group, which
        // git cannot catch - it would leave `index.lock` (every later git command in the repository refused until a
        // person removes it), or a tree that is neither side's. So nothing kills one: no time limit, no stall limit, no
        // output bound (past COMMAND_OUTPUT_BYTES what it says is cut,
        // never it); `cancel` lets its answer go and lets git run on to its end; `close` and `destroy` wait for it with
        // **no bound** - a project's post-checkout hook that hangs keeps them waiting. An app that wants to stay drawn
        // while it waits asks `unfinished` each frame: it holds its quit (or its closing of a repository) while the
        // count is above 0, says so ("Finishing the switch…"), and calls destroy at 0. A cancelled one's output is read
        // on by `done`, `wait` and `unfinished`, so git never blocks on a full pipe. Every one is trusted-only - each
        // runs the project's hooks and filters - and refused for an untrusted handle; every refusal is git's, in its
        // words (the error stream's first line, else the output's last). The new branch, the switch and the stash
        // are status's and refs' to say; `take(context, request, &refused)` answers each: true, or false + error().
        //
        // **Names a person types** (a branch, a start point) go after `--end-of-options`, so one beginning with `-` is
        // never read as an option; each is at most BRANCH_NAME_BYTES and holds no zero byte - refused here - and git
        // checks the rest itself (its words: "'x' is not a valid branch name").
        constexpr uint32_t BRANCH_NAME_BYTES = 255;
        uint32_t unfinished(context_t context); // whole writes still running, cancelled ones among them; cheap, any thread
        // ... **of one repository**: a write asked of it still running, cancelled ones among them - so an app holds a
        // second write of that repository (a switch while its pull merges) and not of another one of the same context.
        // Quit and destroy still ask the context's. 0 for a handle that is not held: a closed repository waited for its
        // whole writes as it closed.
        uint32_t unfinished(context_t context, repository_t repository);

        // **HEAD to `target`**: `git switch --no-guess --end-of-options <target>` - a local branch alone, never one made
        // silently from a remote's of that name (create_branch with BRANCH_TRACK makes that); with SWITCH_DETACH,
        // `git switch --detach --end-of-options <target>`, any commit-ish. "-" is git's own previous branch
        // (`@{-1}`), as on its command line. Empty: refused here.
        //
        // **Its answer is a `switch_t`** (take with one; the plain `take(context, request, &refused)` still answers true
        // for `none` and false + error() in the words otherwise). The switch runs under LC_ALL=C and the library reads two
        // of git's fixed sentences from its error stream - never the app: "Your local changes to the following files
        // would be overwritten" is `local_changes` (the app offers a stash), "untracked working tree files would be
        // overwritten" is `untracked_overwritten` (the app names them; a stash with STASH_UNTRACKED takes them); every
        // other refusal - a name gone, a branch checked out in another worktree, a lock - is `failed`, git's words kept.
        // Shown, git 2.50.1: both sentences, from `switch` and from `switch --create`, and exit 1 for each.
        constexpr uint32_t SWITCH_DETACH = 1u << 0;
        request_t switch_to(context_t context, repository_t repository, string_t target, uint32_t flags = 0, bool *refused = nullptr);
        enum class switch_refusal_t : uint32_t
        {
            none = 0,
            local_changes,         // the switch would overwrite changes to tracked files: nothing switched
            untracked_overwritten, // ... or untracked files the target tracks: nothing switched
            failed,                // any other refusal: `words` are git's
        };
        struct switch_t // a value: nothing owned
        {
            switch_refusal_t refusal;
            char words[256]; // a refusal's: git's first line, escaped (in the C locale)
        };
        // A refusal is an answer: true, `refusal` saying which. False + error() only where the request failed as one.
        bool take(context_t context, request_t request, switch_t *answer, bool *refused = nullptr);

        // **A branch `name` at `start`** (empty: HEAD): `git branch --no-track --end-of-options <name> [<start>]`, a
        // write of one ref, never whole. BRANCH_TRACK: `--track=direct` in its place - the start a remote's branch the
        // new one follows (git refuses it in words when the start is no branch). BRANCH_SWITCH: made and switched to at
        // once, `git switch --no-track|--track=direct --create=<name> --end-of-options [<start>]` - a whole write,
        // answered by a `switch_t` as switch_to's is. A name taken is git's refusal ("a branch named 'x' already exists").
        constexpr uint32_t BRANCH_TRACK = 1u << 0;
        constexpr uint32_t BRANCH_SWITCH = 1u << 1;
        request_t create_branch(context_t context, repository_t repository, string_t name, string_t start = {}, uint32_t flags = 0, bool *refused = nullptr);

        // **The work tree's and the index's changes put away**: `git stash push`, with `--include-untracked` under
        // STASH_UNTRACKED, and `--message <message>` when one is given (one argument, whatever it begins with; no zero
        // byte). **Nothing to save is no failure**: git says "No local changes to save" and exits 0.
        //
        // **Its answer is a `stash_made_t`**: whether a stash was made, and its commit's object name - what an app names
        // where the work went ("Stash and switch", a switch that then fails). Read as `refs/stash` before and after the
        // push (`git rev-parse -q --verify`, two reads either side of the whole write): made where they differ, the name
        // held to hex at the repository's length. A failure of git's is false + error() in its words, as the plain
        // `take` says it.
        constexpr uint32_t STASH_UNTRACKED = 1u << 0;
        request_t stash_push(context_t context, repository_t repository, string_t message = {}, uint32_t flags = 0, bool *refused = nullptr);
        struct stash_made_t // a value: nothing owned
        {
            bool made;            // false: nothing to save
            char object_name[65]; // the stash's commit, made; empty otherwise
        };
        bool take(context_t context, request_t request, stash_made_t *answer, bool *refused = nullptr);

        // **Stash entry `index` (stash@{index}) put back**: `git stash apply --index`, the index's part to the index,
        // or with STASH_POP `git stash pop --index`, dropped once it applies cleanly. There is no drop of an entry by
        // itself.
        //
        // **Its answer is a `stash_apply_t`.** A failed apply is followed by `git ls-files -u -z`: any line is
        // `conflicted` (status shows the conflict), else `failed` in git's words - decided by an exit code and a read,
        // never by words. `kept` says the entry is still there: always for an apply, and for a pop that did not apply
        // cleanly, as git keeps it. **`expected`**, an entry's `object_name` from stash_list: given, the library first
        // reads `stash@{index}` and an entry that is another - a stash made in a terminal since the list moves the
        // indexes - is `changed`, nothing run. Shown, git 2.50.1: a conflicting apply and pop each exit 1 with three
        // unmerged stages, the pop saying "The stash entry is kept in case you need it again".
        constexpr uint32_t STASH_POP = 1u << 0;
        request_t stash_apply(context_t context, repository_t repository, uint32_t index, uint32_t flags = 0, string_t expected = {}, bool *refused = nullptr);
        enum class stash_apply_refusal_t : uint32_t
        {
            none = 0,
            conflicted, // applied with conflicts: the files unmerged, status says which
            changed,    // `stash@{index}` is not the entry `expected` names: nothing ran
            failed,     // any other refusal: `words` are git's
        };
        struct stash_apply_t // a value: nothing owned
        {
            stash_apply_refusal_t refusal;
            bool kept;       // the entry is still in the stash
            char words[256]; // a refusal's: git's first line, escaped, or the library's for `changed`
        };
        bool take(context_t context, request_t request, stash_apply_t *answer, bool *refused = nullptr);

        struct stash_entry_t
        {
            uint32_t index;       // stash@{index}: what stash_apply takes
            int64_t time;         // when it was made: seconds since 1970, UTC (the commit's)
            string_t subject;     // git's: "WIP on main: 1a2b3c4 subject", or "On main: <message>"
            string_t object_name; // the entry's commit, hex at the repository's length: stash_apply's `expected`
        };
        struct stash_list_t
        {
            stash_entry_t *entries; // newest first, at most STASH_LIST_MAXIMUM
            uint32_t entry_count;
            bool more; // there are more than STASH_LIST_MAXIMUM: the oldest are left out
            // Owned: the command's output, which every subject points into, and the entries.
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
            uint32_t _entry_capacity;
        };
        constexpr uint32_t STASH_LIST_MAXIMUM = 1000;
        // **The stash, newest first**: `git stash list -z --max-count=1001 --format=%gd%x1f%H%x1f%ct%x1f%gs`, read strictly - a
        // record of any other form fails in words. A read: any handle, trusted or not.
        request_t stash_list(context_t context, repository_t repository, bool *refused = nullptr);
        bool take(context_t context, request_t request, stash_list_t *stashes, bool *refused = nullptr);
        void close(stash_list_t *stashes);

        // ---- sync: fetch, pull and push (slice 2) ----
        //
        // **What the remote has, and the branch brought level with it.** Trusted-only, each - a fetch runs what the
        // repository's config names (core.sshCommand, a url's insteadOf, credential.helper, a remote's uploadpack) and a
        // pull and a push run hooks - refused for an untrusted handle before anything starts. A remote named is one of the
        // repository's own, its exact name (`git remote`): a URL, a path or a name it does not have is refused in words
        // before anything reaches the remote.
        //
        // **No prompt ever blocks.** No terminal is the child's, GIT_TERMINAL_PROMPT=0, GIT_ASKPASS is empty (so neither
        // core.askPass nor SSH_ASKPASS runs) and SSH_ASKPASS, SSH_ASKPASS_REQUIRE and DISPLAY are taken out: a credential
        // the person's credential helper or ssh agent does not answer is `credentials`, at once. Their words are read in
        // the C locale.
        //
        // **The network part is stopped, never killed half-way**: `cancel` - and `close` and `destroy` - send it SIGTERM,
        // on which git removes its lock files and its temporary pack, and kill it only past SYNC_STOP_GRACE_SECONDS: they
        // wait at most that long. A fetch cancelled leaves the refs it had not updated as they were; **a push cancelled
        // may have reached the remote** - fetch to see. It has no time limit, a slow network being no fault, and is
        // stopped as `stalled` once it says nothing for SYNC_STALL_SECONDS. Pull's merge is a whole write (`unfinished`).
        constexpr float64_t SYNC_STALL_SECONDS = 120.0;    // the network part's silence, past which it is stopped: `--progress` writes about once a second while bytes move
        constexpr float64_t SYNC_STOP_GRACE_SECONDS = 5.0; // SIGTERM, then a kill: what cancel, close and destroy wait at most
        constexpr uint32_t SYNC_WORDS_BYTES = 4u << 10;    // git's and the remote's words kept, the last of them: a failure is said last
        constexpr uint32_t SYNC_PROGRESS_BYTES = 256;      // git's newest progress line, escaped
        constexpr uint32_t SYNC_CHANGES_MAXIMUM = 1000;    // refs a fetch moved, said at most: past it, `more`

        // Why a sync did not do its work: what the app shows and acts on - never a sentence it parses. `none`: done.
        enum class sync_refusal_t : uint32_t
        {
            none = 0,
            detached,        // HEAD on no branch: pull and push have no branch to move
            no_upstream,     // the branch has none (or it is gone): pull refuses; push refuses unless PUSH_PUBLISH
            diverged,        // pull: ahead and behind both - not a fast-forward. `ahead` and `behind` say how far
            rejected,        // push: the remote has commits this branch lacks - fetch, then pull
            remote_rejected, // push: the remote's own refusal (a hook there, a protected branch): `words` is its reason
            credentials,     // a credential was asked for and none was given without a prompt: the person's helper or agent
            unreachable,     // the remote could not be reached: no network, no such host, the connection refused
            stalled,         // the network part said nothing for SYNC_STALL_SECONDS and was stopped
            failed,          // anything else: `words` is git's
        };
        enum class ref_change_t : uint32_t
        {
            added = 0, // a ref the remote has now
            moved,     // one that points elsewhere
            removed,   // pruned: the remote has it no longer
        };
        struct sync_change_t
        {
            string_t name; // the full name: refs/remotes/origin/main, refs/tags/v1
            ref_change_t change;
            string_t old_name, new_name; // object names; empty where there was none (added, removed), and for a push's
        };
        struct sync_t
        {
            sync_refusal_t refusal;
            string_t words; // escaped, at most SYNC_WORDS_BYTES: git's, or the remote's reason; empty for `none`
            // The branch as it stands after - read once the sync ended, refused or not:
            string_t branch;        // refs/heads/<name>; empty: detached
            string_t upstream;      // full name; empty: none
            bool tracked;           // an upstream there: `ahead` and `behind` are known
            uint32_t ahead, behind; // commits on this branch only, and on its upstream's only
            // What moved: a fetch's (and pull's) remote-tracking refs and tags, read before and after and compared - or
            // push's one ref. None, and `more`, where a read passed its bound: never a comparison of half a list.
            sync_change_t *changes;
            uint32_t change_count;
            bool more;
            // Owned: the strings and the changes.
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
            uint32_t _change_capacity;
        };
        // **Where a sync is**, the library's own word - never read from git: an app says "Merging..." where the network
        // part's last line would still read "Receiving objects 100%".
        enum class sync_stage_t : uint32_t
        {
            checking = 0, // the reads before the network part: the remote named, the branch, its upstream, the refs before
            network,      // fetch's or push's network part: `line` is its newest progress
            merging,      // pull's merge, a whole write
            finishing,    // the reads after: the refs and the branch as they stand
        };
        struct sync_progress_t
        {
            char line[SYNC_PROGRESS_BYTES]; // git's newest progress line, escaped ("Receiving objects:  45% (450/1000)")
            int32_t percent;                // read from it where it has one, else -1: shown, never decided by
            sync_stage_t stage;             // where the request is now; set whenever the request is a sync, the line or not
        };

        // **The remote's refs fetched**: `git fetch --progress`, from `remote` - one of the repository's own - or, given
        // none, git's own choice (the branch's remote, else origin). Prune and submodules are the person's own settings.
        request_t fetch(context_t context, repository_t repository, string_t remote = {}, bool *refused = nullptr);
        // **The branch brought level with its upstream, fast-forward only**: its upstream's remote fetched, then - when the
        // branch is behind and not ahead - `git merge --ff-only --no-edit @{upstream}`, a whole write. Ahead and behind
        // both is `diverged`, nothing merged; a merge or a rebase is the person's other word, not this door's.
        request_t pull(context_t context, repository_t repository, bool *refused = nullptr);
        // **The branch sent to its upstream**: `git push --porcelain --progress <its remote> refs/heads/<b>:<its upstream's
        // ref>` - the refspec named, so push.default never chooses what goes; never a force. With PUSH_PUBLISH and no
        // upstream, to `remote` (given none, origin) under the branch's own name, and set as its upstream. A `remote`
        // given beside an upstream must be the upstream's. A refspec past its room (2 * BRANCH_NAME_BYTES + 63 bytes) is
        // `failed`, in words, before anything starts: never a push by a cut name.
        constexpr uint32_t PUSH_PUBLISH = 1u << 0;
        request_t push(context_t context, repository_t repository, string_t remote = {}, uint32_t flags = 0, bool *refused = nullptr);
        // A refusal is an answer: true, `refusal` saying which. False + error() only where the request failed as a request
        // - git not started, a room refused, a form not git's.
        bool take(context_t context, request_t request, sync_t *sync, bool *refused = nullptr);
        void close(sync_t *sync);
        // **The newest progress line**, any frame while it runs: false while there is none yet, or for a request that is
        // no sync's. `stage` is set for a sync's request whether there is a line or not; the line is the network part's
        // newest, kept past it - the stage says it is over.
        bool progress(context_t context, request_t request, sync_progress_t *out);

        // ---- the operation in progress: abort, continue and skip ----
        //
        // **The operation the person saw, ended or moved on**: `git <merge | rebase | cherry-pick | revert | am>
        // --abort | --continue | --skip`, in the repository's root. Each door names the operation it acts on - status's
        // `operation.operation` - and the state is read again first: **another one in progress, or none, is `changed`
        // and nothing runs**, so a button drawn for a merge never aborts a rebase started since in a terminal. Every one
        // is **a whole write** (above: never killed, `unfinished`, waited for) and trusted-only, refused for an untrusted
        // handle. **No editor is ever started**: their environment carries GIT_EDITOR=: and GIT_SEQUENCE_EDITOR=:, git's
        // own "no editor", which outranks core.editor, VISUAL and EDITOR - so a continued merge commits git's prepared
        // message ("Merge branch 'x'", its commented conflict list stripped, as an editor's session strips it), and a
        // rebase's or a pick's step its commit's own message; a reword or a squash takes it unedited.
        //
        // Before continue, two reads decide what git would refuse, by their exit codes and never by words: `git ls-files
        // -u -z` - any line is `unmerged` - and, for a cherry-pick, a revert or am, `git diff --cached --quiet HEAD` - no
        // difference is `empty` (the resolution changed nothing: skip it, or commit it empty in the person's own git). A
        // rebase's step that comes out empty is dropped by git itself, and a merge's may be. `after` is the state read
        // once the write has ended, so a rebase stopped at its next conflict says so, and its step.
        enum class operation_refusal_t : uint32_t
        {
            none = 0,
            changed,  // the operation in progress is not the one named, or there is none: nothing ran
            unmerged, // continue with files still unmerged: nothing ran
            empty,    // continue of a cherry-pick, a revert or am whose resolution changed nothing: nothing ran
            no_skip,  // skip of a merge: git has none. Nothing ran
            stopped,  // it went on and stopped at a later step's conflict - a rebase's, a sequence's: `after` says where
                      // (its `incoming` another commit than before), `words` are git's
            failed,   // git's own refusal - a hook's, a lock's, a rebase's exec: `words` are its
        };
        struct operation_answer_t // a value: nothing owned
        {
            operation_refusal_t refusal;
            char words[256];         // a refusal's: git's first line, or what the reads found; escaped
            operation_state_t after; // the state once it ran (or as it was, refused)
        };
        // Invalid + error() for an untrusted handle, an operation that is `none` or no enumerator, or MAXIMUM_REQUESTS out.
        request_t operation_abort(context_t context, repository_t repository, operation_t operation, bool *refused = nullptr);
        request_t operation_continue(context_t context, repository_t repository, operation_t operation, bool *refused = nullptr);
        request_t operation_skip(context_t context, repository_t repository, operation_t operation, bool *refused = nullptr);
        // A refusal is an answer: true, `refusal` saying which. False + error() only where the request failed as one - git
        // not started, a room refused, a read's answer not its form.
        bool take(context_t context, request_t request, operation_answer_t *answer, bool *refused = nullptr);

        // **A conflicted file's side taken whole, or its markers made again**: `git --literal-pathspecs checkout
        // <--ours | --theirs | -m> --pathspec-from-file=- --pathspec-file-nul`, the paths on its input (stage's rules:
        // repository-relative, literal, none empty, no zero byte). `ours` and `theirs` are for a conflict the markers
        // cannot resolve - a binary, a link, a modify/delete - or a whole file chosen at once; `markers` puts back the
        // conflict a wrong choice resolved: git keeps a resolved conflict's three versions (resolve-undo), so it works
        // after the file was staged too, and leaves it unmerged again. **It does not mark a file resolved**: the file is
        // still unmerged after `ours` or `theirs`, and the app stages it (`stage`), as the person's "accept" does.
        //
        // **It replaces each path's working file** - the person's edits inside a conflicted file included - so an app
        // asks before it calls. **Every path is checked before anything runs, never left to git**, because git given a
        // path that is not in conflict replaces it from the index and throws the person's edits away, exit 0: two reads,
        // `git ls-files -u -z` and for `markers` `git ls-files --resolve-undo -z`, and **the first path that fails
        // refuses the whole request** with nothing run - `not_unmerged` (not in conflict, or for `markers` no conflict
        // to put back), `no_side` (a modify/delete whose chosen side deleted the file). The check and the write are two
        // moments: a state the person's own git changed between them is git's answer, in its words (`failed`). A whole
        // write (above), trusted-only.
        enum class conflict_side_t : uint32_t
        {
            ours = 0,
            theirs,
            markers,
        };
        enum class checkout_refusal_t : uint32_t
        {
            none = 0,
            not_unmerged, // a path not in conflict - or, for `markers`, with no conflict to put back: nothing ran
            no_side,      // a path whose chosen side deleted the file (modify/delete): nothing ran
            failed,       // git's own refusal: `words` are its
        };
        struct conflict_checkout_t // a value: nothing owned
        {
            checkout_refusal_t refusal;
            char words[256]; // a refusal's: the first path that failed, escaped, or git's first line
        };
        // Invalid + error() for no path, an empty one or one holding a zero byte, a side that is no enumerator, an
        // untrusted handle, or MAXIMUM_REQUESTS out.
        request_t conflict_checkout(context_t context, repository_t repository, const string_t *paths, uint32_t path_count, conflict_side_t side, bool *refused = nullptr);
        // A refusal is an answer: true, `refusal` saying which. False + error() only where the request failed as one.
        bool take(context_t context, request_t request, conflict_checkout_t *answer, bool *refused = nullptr);

        // ---- ignore sources: git's own two, for the walk ----

        // **The repository's ignore sources beyond its per-directory files**, read as git reads them (dir.c's
        // setup_standard_excludes): `info/exclude` in the common directory, a linked worktree's too, and
        // `core.excludesFile` - as `git config --path` resolves it (`~` expanded, a relative value the work tree's
        // root's), or when unset git's documented default, `$XDG_CONFIG_HOME/git/ignore` when that is set and not
        // empty, else `$HOME/.config/git/ignore`. Both are read **following links** - git reads these two so, and only
        // its per-directory files without (a dotfiles `~/.gitignore` is a link) - and neither at IGNORE_MAXIMUM_BYTES
        // or more (refused from its size before a byte is read). A file that is missing or cannot be read has no
        // rules, as git skips it. Parsed with the repository's own `core.ignoreCase` (`git init` writes true on
        // macOS), which the answer carries for the walk's per-directory files too.
        struct ignore_sources_t
        {
            string_t exclude_path;         // <common directory>/info/exclude
            string_t excludes_file_path;   // core.excludesFile as git resolves it, or its default; empty for none
            string_t excludes_file_origin; // the configuration file that set it; empty for the default
            bool ignore_case;              // core.ignoreCase; false when unset, git's default. Give it to walk_description_t::rule_options
            // Parsed as one chain in the order git asks them - info/exclude, then core.excludesFile - so the two never start
            // a walk's chains past IGNORE_MAXIMUM_PROGRAMS or IGNORE_MAXIMUM_PROGRAM_TOKENS: one that would take them past
            // is `too_large`, not followed, said.
            filesystem::ignore_rules_t exclude;
            filesystem::ignore_rules_t excludes_file;
            // Owned: the paths, and both files' rules.
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
        };

        // Three short commands in turn (the setting, core.ignoreCase, the exclude file's path), then both files read
        // and parsed on the jobs context - about 20 ms, never per keystroke. **Ask again** when either file changes
        // (watch both, missing or not), when `excludes_file_origin` or `<common>/config` does, and at each status
        // refresh: a value set in a configuration file nobody watches is seen then.
        request_t ignore_sources(context_t context, repository_t repository, bool *refused = nullptr);
        bool take(context_t context, request_t request, ignore_sources_t *sources, bool *refused = nullptr);
        void close(ignore_sources_t *sources);
        // The two as walk_description_t::extras wants them, highest first - info/exclude, then core.excludesFile, as
        // git's last added outranks its first - into `extras`, which holds two. -> 2. Valid while `sources` is.
        uint32_t list_ignore_extras(const ignore_sources_t &sources, const filesystem::ignore_rules_t **extras);

        // ---- conflict marker sizes: the markers git's merge writes into a path ----
        //
        // **A path's `conflict-marker-size` attribute, as git resolves it** - `git check-attr -z --stdin
        // conflict-marker-size`, the paths on its input, never in an argument, so no count of them meets the argument
        // limit: the work tree's `.gitattributes` (the index's where one is not checked out), `info/attributes` and
        // `core.attributesFile`, macros expanded. What `text::conflict_options_t::marker_size` takes, so a file whose
        // attributes widen its markers shows its regions. **A read: any handle, trusted or not**, with the stops -
        // check-attr runs no program: it reads attribute files, which hold no include, and a macro only names other
        // attributes. A repository's own `core.attributesFile` may name any file; one that never ends (a FIFO) is ended
        // with the command at `command_seconds`. git itself refuses an attributes file of 100 MB or more and skips a line
        // past 2048 bytes (read in git's attr.c, not shown).
        //
        // **The value is git's rule** (merge-ll.c's ll_merge_marker_size: `atoi` of it, and 7 where that is not above
        // 0; read, not shown), but past `text::CONFLICT_MARKER_SIZE_MAXIMUM`, where no region is looked for: a marker
        // line a gigabyte long is never searched for, and a number past `int` - C's undefined `atoi` in git - is never
        // guessed at.
        enum class marker_size_kind_t : uint32_t
        {
            unspecified = 0, // no attribute names it: git's 7, text::CONFLICT_MARKER_SIZE
            sized,           // a number from 1 to text::CONFLICT_MARKER_SIZE_MAXIMUM: markers of that many
            not_a_size,      // set with no value, unset, no number, 0 or below: git writes 7, as `size` says
            too_large,       // a number past text::CONFLICT_MARKER_SIZE_MAXIMUM: `size` 0, no region looked for
        };
        constexpr uint32_t MARKER_SIZE_VALUE_BYTES = 32; // of a value, kept to say it: the rest is cut (`value_cut`)
        struct marker_size_t
        {
            string_t path; // as asked, and as git gave it back: an answer for a path not asked, or out of order, is refused whole
            marker_size_kind_t kind;
            uint32_t size; // for text::conflict_options_t::marker_size; 0 for `too_large`
            // **The attribute's value as git says it** - "unspecified", "set", "unset" or the value, a stranger's bytes from a
            // `.gitattributes` - its first MARKER_SIZE_VALUE_BYTES, control bytes and bytes that are no UTF-8 escaped as
            // `\xHH` as git's other words are, a `\` doubled. Zero-ended.
            char value[4 * MARKER_SIZE_VALUE_BYTES + 1];
            bool value_cut; // the value was longer
        };
        struct marker_sizes_t
        {
            marker_size_t *sizes; // one a path asked, in the order asked
            uint32_t size_count;
            // Owned: the sizes, and the answer's text the paths point into.
            allocator_t *_allocator;
            char *_text;
            uint32_t _text_bytes;
        };
        // **The marker sizes of `paths`**, repository-relative with '/' (or absolute inside the work tree), in one
        // command. A path outside the work tree fails the request in git's words; no path, an empty one or one holding a
        // zero byte is invalid + error() with nothing started. **The answer is checked against the ask**: a record for a
        // path not asked, out of order, or more or fewer records than paths fail the request in words - never an answer
        // indexed with. Cancelled, as every request is.
        request_t marker_sizes(context_t context, repository_t repository, const string_t *paths, uint32_t path_count, bool *refused = nullptr);
        bool take(context_t context, request_t request, marker_sizes_t *sizes, bool *refused = nullptr);
        void close(marker_sizes_t *sizes);
    } // namespace git
} // namespace pyco
