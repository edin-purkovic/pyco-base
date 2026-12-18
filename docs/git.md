# git

`pyco_git.h`, `libpyco-git.a` - git through the `git` program. Opt-in, as `pyco_json.h` and `pyco_svg.h`
are: an app links it only when it speaks git, and `pyco-link-tests` fails the build if the core ever reaches it.

**Through the program, never a reimplementation of git's object store.** The program is the reference: it reads every
repository format and extension, and a library of its own would lag it. Everything is read from git's machine forms
(`-z`, `--porcelain`), over the process module (`docs/process.md`): one I/O thread per git context, every command its
own process group, killed and reaped when it is done with.

| Step | What | State |
| --- | --- | --- |
| 1 | The library, the context and repositories, the floor, a child's environment, discovery, blame's quoting undone | built |
| 2 | The request model, and `status --porcelain=v2 -z` | built |
| 3 | Blobs through one long-lived `cat-file --batch-command` per repository, by object name alone; as checkout writes them; entries | built |
| 4 | Change lists from `diff-tree` and `diff-index --cached`; the gutter: `text::diff` over a decoded base, `ui::make_code_changes` | built |
| 5 | Blame of what the person sees: `blame --incremental --contents -`, the buffer piped in, streamed | built |
| 6 | Log streamed, refs, worktrees listed, added and removed; a stream's limit is its silence | built |
| 7 | git's ignore sources - info/exclude and core.excludesFile, with core.ignoreCase - read for the walk | built |
| 8 | The index: one file's hunks, paths and hunks staged and unstaged, on a trusted handle | built |
| 9 | A commit of what is staged, on a trusted handle | built |

## The floor: git 2.38

`safe.bareRepository` arrived in 2.38 (October 2022). It is the stop that refuses a bare repository a folder brings
inside itself, and an older git ignores the setting, reading such a repository's config as it always did. `cat-file
--batch-command` and `worktree list --porcelain -z` are 2.36's (April 2022). `create` asks `git version` once and
refuses an older git in words that name the version found ("pyco's git library needs git 2.38 or newer") - Ubuntu
22.04's stock git, 2.34.1, is below it; macOS's Xcode git and Git for Windows are well above. The version is read from "git version 2.50.1 (Apple
Git-155)", "git version 2.45.1.windows.1", "git version 2.36.0.rc2": the first three numbers, a missing third read as
0. A program that answers anything else is refused, as is no `git` on PATH and a `program` that cannot be started.

**The program is found once, when the context is made**: `process::find_program` gives the absolute path
of `program` - a relative path taken from the app's working directory, a name searched for on the app's PATH's absolute
entries alone - and every command after starts that file. Commands run in the repository's directory, often a folder
the person just opened; a name searched for again there, through an empty PATH entry (a shell's stray `:`) or a relative
one (`bin`, `.`, `./node_modules/.bin`), would run a `git` the repository ships, with the person's rights, at the first
`open`. A name not found says how many empty or relative entries were not searched.

The scope is read-only - status, a file's text at a commit, blame, log, diff, refs - plus worktrees listed, added and
removed. Staging and commits are planned.

## What a git child is given

- **The app's environment without what a hook leaves in it**: `GIT_DIR`, `GIT_WORK_TREE`, `GIT_INDEX_FILE`,
  `GIT_OBJECT_DIRECTORY`, `GIT_ALTERNATE_OBJECT_DIRECTORIES`, `GIT_COMMON_DIR`, `GIT_NAMESPACE` and `GIT_PREFIX`. An
  app started from a hook or by `rebase -x` has them, and every command would answer about the hook's repository and
  not the one asked about.
- **Nor the person's command-line configuration**: `GIT_CONFIG_PARAMETERS`, and `GIT_CONFIG_COUNT` with its
  `GIT_CONFIG_KEY_n` / `GIT_CONFIG_VALUE_n` pairs (the first 64; git reads a pair only through the count, which is
  removed, so the rest are inert). Malformed, either one makes every git fail.
- **The stops: what a folder brings starts no program and opens no file outside it**. Five
  settings in the command's scope, as `GIT_CONFIG_COUNT=5` and its pairs after every removal, which no file of a
  repository's outranks - and which git hands to a submodule's git, so a submodule's own config is held to them too:
  - `safe.bareRepository=explicit`: a bare repository found by walking up - one a folder ships inside itself, its
    config naming a work tree elsewhere and any program - is refused, and `open` reads git's refusal as no work tree,
    as for any bare repository. pyco base never names one by `GIT_DIR`. git honours `safe.bareRepository` from 2.38
    on, which is why 2.38 is the floor.
  - `core.fsmonitor=false`: no monitor program a repository names runs at a status, and no built-in daemon is left
    running in a folder.
  - `core.hooksPath`: **the context's git program's own path**, made once at `create`. It is a file, so
    `<it>/<hook>` is no file on any platform and no hook runs at `worktree_add` or any later write; and it is
    absolute, as `/dev/null` is not to Git for Windows (the current drive's `\dev\null`) nor `NUL` (a directory of that
    name in the work tree). Never empty, which would mean `.git/hooks`.
  - `fetch.bundleURI` empty: a lazy fetch's bundle URI, which git 2.41 to 2.44 read inside git before any program
    starts, is never fetched.
  - `mailmap.file` empty: a file a repository's config names - a device, a FIFO that holds a log forever - is never
    opened. The work tree's own `.mailmap` still names the authors.
  - A repository's own filter drivers are not stopped yet: a trust gate or an override is still to be
    chosen.
- **The lazy fetch starts nothing**. Reading an object a partial clone lacks makes git fetch it from
  the promisor remote, starting the upload-pack, ssh command, credential helper or askpass program the repository's
  config names. `GIT_NO_LAZY_FETCH=1` (git 2.45 on) fetches nothing; `GIT_ALLOW_PROTOCOL=no_protocol` (git 2.6.1 on)
  refuses every transport before its program starts, for an older git - `_` is no URL scheme's character, so no remote
  names it. **What a lacking object answers**: a blob `missing`; a status of a clone lacking its trees, a blame or a
  log reading a lacking blob fail in git's words. So a person's own `--filter` clone shows nothing for a file whose
  blob was never fetched until their own git fetches it.
- **PATH: the app's absolute entries alone**. git starts some programs by name - a filter's
  command, the shell's - and searches the PATH it was given from the repository's directory: an empty entry or a
  relative one (`bin`, `.`) would find a program the folder ships. Those entries are dropped, the order of the rest
  kept, and PATH is removed when none is left - never empty, which is the working directory. That is the process
  module's rule for every child (`docs/process.md`); git itself is started by the absolute path the context found.
- **Its words are escaped**: what reaches a failure's words of git's bytes - the first line of its
  error stream, a record quoted - has each control byte written `\xHH` and a backslash `\\`, so a path, a ref or a
  remote's URL a repository names never colors, moves or clears a terminal's text in a log line.
- **No other `-c` setting**, since no setting changes a form pyco reads - each shown by hand: `-z` prints
  names unquoted whatever `core.quotePath` says, and blame's `filename`, the one place it quotes, reads back to the same
  bytes in either of its forms; `color.ui=always` colors none of status -z, ls-tree and ls-files -z, diff-tree -z,
  cat-file, blame --incremental, nor log -z with a `--format` and `--name-status`. A pin no case can tell from its
  absence is a second copy of git's rule. A later form that depends on a setting passes it, with the case that shows it.
  The person's own configuration applies - and where it decides *what* is shown - an excludes file,
  `submodule.<name>.ignore`, the work tree's .mailmap - it is the project's word, as in their own git. Not where it
  names a program or a file outside the repository: the stops above, and blame's flags below.
- **`GIT_TERMINAL_PROMPT=0`**: a remote that asks for credentials would ask on the app's terminal - the child would
  hang where nobody can answer. Refused at once instead, in git's words. No command of pyco base's reaches a remote
  now (the lazy fetch above); it stays for a git that would. No case drives it: it needs a remote that authenticates.
- **No pager can start**: git pages only when its output is a terminal, and every command's output is a pipe to the
  library - so no pager variable is set, as it would be a second copy of git's own rule.
- **No locale is forced**: only machine forms are read, and what git says on its error stream is shown - the first
  line, in a failure's words - and never parsed.
- **Read-only commands take no optional lock** (`--no-optional-locks`), so a refresh never holds `index.lock` while
  the person's own git runs.

## Paths

**Bytes as git gives them**: repository-relative with `/`, unquoted - `-z` everywhere - and never re-encoded. On macOS
git's names are NFC (`core.precomposeUnicode`) whatever the disk says, and they are compared as git's bytes.

**Blame quotes a name** - the one form read without `-z`. A name with a control character comes back C-quoted -
`"néw\nline.txt"` for one with an é and a newline, the é raw with `core.quotePath` off; with it on the é too is octal,
`"n\303\251w\nline.txt"`. The library undoes either to the name's bytes (git's quote.c: `\a \b \t \n \v \f \r \" \\` and
three octal digits), and refuses an escape git never writes.

## Contexts and repositories

```cpp
git::context_t git = git::create({.allocator = allocator}); // asks `git version`: invalid below 2.38
git::repository_t repository = git::open(git, "/work/project/src");
if (git::is_valid(git, repository))
{
    git::root(git, repository);             // "/work/project"
    git::git_directory(git, repository);    // "/work/project/.git"
    git::common_directory(git, repository); // shared by its worktrees: objects, refs, info/exclude
    git::object_name_length(git, repository); // 40, or 64 in a SHA-256 repository
}
git::close(git, repository);
git::destroy(git); // closes every repository: waits for every write, kills and reaps whatever else still runs
```

- **`create` and `open` block**, each for one short command (at most the description's `command_seconds`; 0 -> `COMMAND_SECONDS`, 30): never on a jobs worker.
  What a repository is asked is a request the app polls, its output parsed on the jobs context the
  description names - or, with none, by `take` on the thread that calls it.
- **`open` finds the work tree as git does**, in one `git rev-parse --path-format=absolute --show-toplevel
  --absolute-git-dir --git-common-dir --show-object-format` from the directory: a subdirectory's repository, a linked
  worktree (its `.git` a file naming `.git/worktrees/<name>`, its common directory the main one's `.git`), a
  submodule (`.git/modules/<name>`), a SHA-256 repository. **Outside every work tree is an answer, not a failure**
  - a directory in no repository, a bare repository, a `.git` directory itself: invalid, with
  `open(git, directory, &no_work_tree)`'s `no_work_tree` true, error() untouched and nothing logged, since an app asks
  of folders in no repository as a matter of course. A failure - no git to start, a `.git` file naming nowhere, a
  repository git refuses - is invalid with it false and error() in git's words. The two are told apart by git's own
  words, asked in the C locale (`LC_ALL=C` on this one command), where they are untranslated and the same in every git
  from 2.36 on: "not a git repository (" and "this operation must be run in a work tree" are the miss; a broken `.git`
  file's "not a git repository: <path>", with no "(", is not. It is the one place pyco reads git's words.
- **A repository whose own path holds a newline cannot be opened.** rev-parse has no `-z` for those lines, so a path
  with a newline cannot be told from two lines; the four lines are asked for exactly, and a fifth refuses the answer
  whole rather than reading a wrong path.
- A repository is a record of where things are: the same directory opened twice is two handles.
- **`close` ends what the repository still runs.** Each request asked of it and not yet taken fails in words ("its
  repository was closed"): its command is killed with its group, its cat-file is let go, and an answer had but not
  taken is dropped. Nothing started for it answers after, so a trust withdrawn is immediate for every read. **A write
  is waited for first** and never killed ("A write is never killed half-way", under "Branches and the stash"); only a
  trusted handle runs most of them. Its requests' handles stay until taken or cancelled, as every failed request's do.

## Trust

**Trust is fixed at open, for the handle's life**: `git::open(git, directory, &no_work_tree, &refused, {.trusted =
true})`. A change of trust is a new handle (close it, open again). An app keeps which folders the person trusts; the
library takes the flag.

- **Untrusted, the default**, is every stop of "What a git child is given" and **the repository's own filter drivers
  neutralised**.
  - At open, after rev-parse, one `git config --null --show-scope --get-regexp` lists the drivers' keys,
    `core.fsmonitor` and `extensions.partialClone`, with every stop, so it starts nothing.
  - For each driver whose clean, smudge or process the repository's own config defines (local or worktree scope, an
    include among them), every later command hands git that field back: the person's own global or system value, or
    nothing. `required` is set to false.
  - Only those fields: git skips a driver's clean and smudge wherever its `process` is set at all, so a process the
    repository never set is left alone.
  - So status hashes a filtered file as stored (git-crypt's reads as modified), a blob with a path comes as stored, and
    no program the repository names runs.
  - At most `MAXIMUM_FILTER_DRIVERS` (64). Past it, or a listing that fails, open fails in words: never a handle that
    would run them.
- **Trusted** runs git as the person's own would: their monitor, hooks, filters, lazy fetch, bundle URI and mailmap
  file. Two stops stay: `safe.bareRepository=explicit`, and PATH's absolute entries alone. The forms the library reads
  stay too. **Trust also covers what a sync starts** (fetch, pull and push, below): the repository's
  `core.sshCommand`, a URL's `insteadOf`, `credential.helper`, a remote's `uploadpack` and `receivepack` (a local path
  remote's run here), proxies, and the hooks a pull's merge and a push run. None of these is pinned, since pinning them
  would break the person's own setups (an ssh agent named in `core.sshCommand`, a company's `insteadOf`). A folder that
  came from elsewhere with its `.git` brings them all, which is why a sync is refused until the folder is trusted.
- **`git::trusted(git, repository)`** reads back what open fixed.
- **`git::stopped(git, repository)`** says what the stops turned off that the repository's own config names, so an app
  marks a folder "limited" only where something was:
  - `STOPPED_FILTERS`: its own driver, so files it filters read as stored;
  - `STOPPED_FSMONITOR`: status walks the tree itself;
  - `STOPPED_LAZY_FETCH`: an object not fetched is missing, never fetched.

  It is 0 for a trusted handle.
- `create`'s `git version` and open's own rev-parse and listing run with every stop, whatever is asked: trust belongs
  to a repository open has not yet found.

## Requests

**What a repository is asked is a request**: its command started on the context's process thread, its output gathered
as it comes (held up to `COMMAND_OUTPUT_BYTES`, so a command never waits on the app's next look) and, once it has ended,
parsed - on a worker of the jobs context the description names, or by `take` on the calling thread when none is
named - into a result made with the context's allocator.

```cpp
git::request_t asked = git::status(git, repository);
// each frame - a command's bytes, its end and a parse's end each wake the loop:
if (git::done(git, asked))
{
    git::status_t status = {};
    if (git::take(git, asked, &status)) { ... }  // else error(): git's own first line, or the record that is not porcelain v2
    git::close(&status);
}
```

- `done` never blocks; `wait` does, for tools and tests, and helps with a parse on the jobs context while it waits.
  `take` answers once and lets the request go, its result the caller's until `close`; before the answer it refuses
  ("its answer has not come yet") and keeps the request.
- `cancel` lets a request go unanswered: a command still running is killed with its group and reaped, a parse on a
  worker is waited for, an answer never taken is let go. `destroy` does the same for every request it still holds.
  **But a write** (every one: the index's, a ref's, a switch, a stash, a worktree) is never killed half-way:
  "Branches and the stash" below.
- `wait` and `cancel` never on a jobs worker. Any other thread may ask.
- **A refused room is told from every other failure**: `create`, `open`, every request and every `take` and
  `take_part` end with `bool *refused = nullptr`, written always where given - true only where a room of the context's
  allocator was refused, on whichever thread met it (the caller's, the process thread's, a parse's worker). `error()`
  says so too; nothing was written past the room; a request whose root or arguments were not had was never started, so
  no git runs in a directory nobody asked for; and the same ask made again with the room had is whole. No git, an old
  git, no work tree, git's own refusal, a command past its time and a full queue (`MAXIMUM_REQUESTS`) leave it false:
  an app asks again on `refused`, and says the error otherwise. The process module answers its own rooms the same way
  (`create`'s `*refused`, a refused spawn's `ENOMEM`, a write's `refused_room`, `process::refused` for a stream closed
  for want of room), and git reads each as refused.

## Status

`git --literal-pathspecs --no-optional-locks status --porcelain=v2 -z --branch --show-stash --untracked-files=<mode>
[-- <path>]`, read-only: the index is never written behind the person's own git - a plain status refreshes it and
writes it back when a file's stat moved.

`git::status(git, repository, path = {}, untracked = untracked_t::all)`:
- **`path`**, repository-relative with `/`, keeps the answer to a folder and everything under it, or one file, matched
  **literally**: `d*` is the name `d*`, never a pattern. A member that is a folder inside a larger repository asks its
  own, so the answer is its files alone and the output bound is spent on them. The branch line and its counts are the
  repository's whatever the path. A path with a zero byte is refused, as no argument carries one.
- **`untracked`** chooses what is said of files git does not track:
  - `all` (0): every file;
  - `normal`: a folder holding only untracked files as the one entry `dir/`, bounded by folders rather than files, so
    a `node_modules` not ignored is one entry;
  - `none`: no untracked entry.

- **The headers**: HEAD's commit, or `initial` in a repository with no commit; the branch, or `detached`; its upstream,
  and how far ahead and behind when that upstream is present; the number of stashes. A header the parser does not know
  is skipped, as git's documentation asks.
- **The entries**, in git's order (which it leaves undefined): changed (`1`), renamed or copied with its score and
  original path (`2`), unmerged with its three stages (`u`), untracked (`?`); ignored (`!`) is read when present and
  never asked for. Each has its staged and unstaged change (git's letters as `change_t`), a submodule's own state from
  its `S<c><m><u>` field, the modes as their octal values and the object names as hex at the repository's length.
- **Names are bytes**: with `-z` status prints a path unquoted whatever `core.quotePath` says (shown by hand with
  `core.quotePath=true`), so a name with an é and a newline reads back as its bytes.
- **What the flags stand for**: `--show-stash` and `--untracked-files` say what `status.showStash` and
  `status.showUntrackedFiles` would otherwise decide. Porcelain v2 reads neither `status.aheadBehind` nor (under `-z`)
  `core.quotePath`, so no flag stands for those - a flag no configuration can change would be a second copy of git's
  rule. `--find-renames` is left to the person's `status.renames`: whether a move shows as a rename is what they see in
  their own git too.
- **Refused whole** when a record is not porcelain v2 - a letter, a mode, a score, an object name of the wrong length,
  a record cut short - in words that name the record; never half a status.

## Blobs

**A blob as stored is asked of the repository's own `git --no-optional-locks cat-file --batch-command`**: one
long-lived child a repository, started at its first blob, written `contents <name>` for each and kept until the
repository is closed. One process for every blob, where a `git show` a file costs a process each - measured here on 200
small files, 9.7 ms a `git show` against 0.09 ms an ask of a child already running (1 ms to start it).

```cpp
git::request_t asked = git::blob(git, repository, entry.objects[0]);              // as stored
git::request_t shown = git::blob(git, repository, entry.objects[0], entry.path); // as checkout writes it there
...
git::blob_t blob = {};
if (git::take(git, asked, &blob)) { blob.missing ? ... : ... blob.bytes ... }
git::close(&blob);
```

- **By name alone**: the full name at the repository's length (40, or 64 in a SHA-256 repository), either case. Anything
  else is refused before a byte is written - "HEAD" or a short prefix would be resolved by git, and a name holding a
  newline would be a second command.
- **Unbuffered**: git answers each ask as soon as it is made. With `--buffer` every write would need a `flush`, and a
  flush forgotten is a hang; it pays only for thousands of asks at once.
- **Answers are matched by their order**, git's contract - never by the name in them: a replace ref answers with the
  asked name and the replacement's bytes. Replace refs are honoured, as by every git command the person runs.
- **`missing` is an answer**, not a failure: an object the repository does not hold - a submodule's commit, which lives
  in the submodule's objects, among them. An object that is no blob (a tree, a commit) fails in words, its answer read
  through.
- **Framed as it comes, by the thread that polls**: `done`, `wait` and `take` frame whatever the child has said into the
  requests that asked, under the context's lock - a copy, and no job. The child holds back at most 4 MiB
  (`_BATCH_OUTPUT_BYTES`), past which git waits in its write: one poll copies at most that much, and a blob costs its own
  one allocation and that, never twice its size.
- **`blob_bytes`** (the description's; 0 -> `BLOB_BYTES`, 64 MiB): the size in an answer's header is checked before a
  byte is kept. Past it the request fails naming the size and the blob is never read - the child is let go at once, and
  what was asked behind it is asked again, in its order, of a new child.
- **A child that dies** fails what was asked of it in words - the first line of what it said, or its signal - and the
  next blob starts another. An answer it finished before it died is answered.
- **A child that stalls** - asked, and silent for `command_seconds` (a disk that hangs, a file system that never
  answers) - is killed by
  the process module's stall limit (`process::set_stall_limit`), armed while something is asked of it and cleared when
  nothing is. Its clock starts again at every byte, and stands still while the child waits at its 4 MiB for the app to
  poll: a child held back by the app is not stalled, however long the app works before it asks again.
- **A cancelled blob is still read through**, and dropped: the answers behind it depend on it.
- **Closing the repository** kills its child; every blob still asked of it fails, "its repository was closed".

**A blob as checkout writes it, with a path**: `git cat-file --filters --path=<path> <name>`, run once. The end-of-line
conversion (`core.autocrlf`, the `text` and `eol` attributes) and the smudge filters (git-lfs among them) of the path's
attributes in the work tree as it is now - what an editor's gutter compares the person's buffer against, where the raw
bytes would mark every line of an autocrlf checkout changed. A process a blob, about 10 ms, never per keystroke.

- **Not through the long-lived child, which cannot**: under `--filters` git frames an answer by its size before
  conversion (`blob 4` and then the 6 bytes of "x\r\ny\r\n"), so nothing in the stream says where a converted answer
  ends; and `--batch-command --filters` never splits the path off the name at all. A one-shot's answer is its whole
  output.
- **`missing` is never answered there**: git says a missing object only on its error stream, which is never parsed, so a
  path ask of a missing object fails in git's words. An app gets its names from `entry`, where a missing one is a real
  failure anyway.
- A smudge filter that fails and is not `required` gives the bytes as stored, as checkout writes them then; a required
  one fails in git's words; one that hangs is killed at `command_seconds`.
- VS Code's quick diff shows `git show <ref>:<path>`, the bytes as stored: its text model takes a CRLF and an LF alike as
  a line's end, so an end-of-line conversion shows nothing, but no smudge filter is applied.

## Entries

**What a revision's tree or the index holds at a path** - its mode and object name, and the index's three stages of a
conflict: `git::entry(git, repository, revision, path)`, `git --literal-pathspecs --no-optional-locks ls-tree -z
--full-tree --end-of-options <revision> -- <path>`; or `git::index_entry(git, repository, path)`, `ls-files -s -z --
<path>` - run in the work tree's root so the paths are the repository's.

- **The index is `index_entry`'s, and `entry` refuses an empty revision**. A status's commit is empty before
  the first commit, and an empty revision once meant the index: asked with it, the index's entry answered for HEAD's,
  silently. HEAD is asked by its name: `git::entry(git, repository, string("HEAD"), status.entries[0].path)`.
- **The revision and the path are `string_t`**, so what an answer holds is asked with as it is.
- **Every path literal**: a pathspec's wildcard would match other paths (`d/a*b` matches `d/axb`), and a path starting
  with ':' would be read as a pathspec's magic.
- **`--end-of-options`**: a revision is never read as an option, whatever it starts with.
- **Kept to the path exactly**: a directory's path lists its children, which are not it. A revision holds a directory
  (mode 040000); the index holds only files, so a directory is `missing` there. A submodule's entry is its commit
  (0160000), and its blob is `missing`.
- `missing` is an answer - HEAD before the first commit's too (below); a revision git cannot resolve fails in git's
  words.

## HEAD before the first commit

**A repository just made is as ordinary as a folder outside git**: its HEAD names a branch with no commit,
and what is asked of HEAD there is answered - nothing logged. `entry` at "HEAD" is `missing`; `log` of HEAD is empty;
`blame` of HEAD is `missing` (`blame_t::missing`, with `contents` or without: there is no commit to blame on, and
"uncommitted" would make one up); `changes` from "HEAD" compares from the empty tree - in the repository's object
format, SHA-1's or SHA-256's - so every file of `to`, the index's or a revision's, is added. Untracked files are never
`changes`', there as anywhere.

- **git's words cannot tell it** from a name that does not exist ("Not a valid object name", "ambiguous argument",
  "bad revision" are a typo's too), so **a request at HEAD that failed is followed up**, and only then:
  `rev-parse --verify -q HEAD^{commit}` - exit 1, HEAD is no commit - and `symbolic-ref -q HEAD` - exit 0, it names a
  branch. Both: no commit yet, the answer above. Anything else - HEAD is a commit, or names no branch - gives the
  request's own words back, and it fails as ever. The commit is asked, not the name: `rev-parse --verify -q HEAD`
  answers a detached HEAD at a missing object with that object's name, and only `^{commit}` finds it is none - a broken
  repository, which the second ask, finding no branch, keeps failing.
- **A request that succeeds costs nothing**: the follow-up runs only after a failure. A check made first would be one
  more process on every HEAD request - each about as long as the request itself, doubling every gutter refresh.
- **At HEAD** is exactly "HEAD" for `entry` and `changes`, and no revision for `log` and `blame`. A misspelt name, the
  unborn branch's own name ("main" before its first commit) and an object name the repository has not still fail in
  git's words.
- Parsed as status is, on the jobs context or by `take`.

## Changes

**What differs between two revisions, or a revision and the index** - `git::changes(git, repository, from, to,
path)`, with an empty `to` for the index: `git --literal-pathspecs --no-optional-locks diff-tree -r -z -M -l1000
--end-of-options <from> <to>`, or `diff-index --cached` for the index, a `path` after `--`. Each record is a
`change_entry_t`: status's `change_t` letter (modified, added, deleted, renamed, copied, type_changed, unmerged), a
rename's score and the path it came from, both sides' modes and object names - 0 and empty on a side the path is not
on.

- **Never against the work tree.** A raw diff against the work tree (`diff-files`, `diff-index` without `--cached`)
  reports a file whose stat moved and whose bytes did not as modified, with the null name - shown after a `touch` - and
  porcelain `git diff --raw`, which refreshes, writes `.git/index` even under `--no-optional-locks`. Status refreshes
  in memory and writes nothing, so the work tree's changes are status's.
- **Plumbing, which reads none of the diff.* settings** a porcelain diff does - `diff.renames`, `diff.relative`,
  `diff.noprefix`, `diff.mnemonicPrefix`, `diff.orderFile`, `diff.ignoreSubmodules`, `submodule.recurse` and
  `core.ignoreCase` were each shown to change nothing - **but `diff.renameLimit`**, which turned a close rename into an
  addition and a deletion at 1, and which `-l` pins at `RENAME_LIMIT` (1000, git's own default). Exact renames are
  found by their names, past any limit; inexact ones cost a similarity check a pair of an addition and a deletion,
  which the limit bounds. Past it renames come as additions and deletions, as git gives them - it says so only on its
  error stream, which is never parsed. Copies (`-C`) are not asked for: found only among changed files, and
  `--find-copies-harder` is costly.
- **`submodule.<name>.ignore` is honoured** - the project's word on what to show, as an excludes file is, not on how a
  record reads: with `all` in `.gitmodules` or the configuration a submodule's move is left out of changes, as the
  person's own `git diff` leaves it, and out of status while it is not staged - a staged move status still lists, git's
  own documented exception, as the person's `git status` does (`dirty` and `untracked` are about its work tree, which
  a comparison of trees and the index never sees).
- `-z` names objects in full whatever `core.abbrev` says, so no flag stands for it.

## Line counts

**Every changed file's added and removed lines, in one ask** - what a Changes page shows beside a file folded shut:
`line_counts(git, repository, side, path)` runs `git --literal-pathspecs --no-optional-locks diff [--cached] --numstat
-z -M -l<RENAME_LIMIT> --no-color --no-ext-diff --no-textconv --submodule=short --no-relative -- [path]`: the work tree
against the index (`unstaged`), or the index against HEAD (`staged`; the empty tree before the first commit).
`line_counts_between(git, repository, from, to, path)` runs `git diff-tree -r --numstat -z -M ... --end-of-options
<from> <to>`, with the history's rule (`commit_changes`, `hunks_between`): **both are object names** at the repository's
length, checked before either is an argument - a revision beginning with `-` is refused there, never read as an option -
and **an empty `from` is a root commit's**, counted from the empty tree in the repository's object format.

- Each file is `{ path, original_path, added, removed, binary }`. A rename is paired as status pairs it (`-M`, with
  `RENAME_LIMIT` pinned), and a binary's counts are git's `-` and `-`: `binary`, both 0.
- **Read strictly.** Each count is digits, at most nine; a record of any other form fails the answer in words, as does
  output past `COMMAND_OUTPUT_BYTES`. Past `LINE_COUNTS_MAXIMUM` files the rest are left out and `more` says so. A path
  is a stranger's bytes, as status's are: the app escapes it where it draws it.
- **No program the repository names runs** (`--no-ext-diff`, `--no-textconv`), and the person's `diff.*` config
  decides nothing: every form that changes the counts is named by a flag. A read, for any handle.

## The gutter

**The change bar against git, without a git process per keystroke.** The pieces are pyco base's own - a document's
sources and versions, `text::diff`, `ui::make_code_changes`, `text::decode_text` - and git gives the base:

1. **The base's name.** For a file status lists, its record's `objects[1]` (the index) and `objects[0]` (HEAD); for one
   it does not, `index_entry(git, repository, path)` and `entry(git, repository, string("HEAD"), path)` - `missing`
   before the first commit. After each status the
   app refreshes, a name that changed is read again; the same name, nothing (a `.gitattributes` change re-reads every
   open base: the conversion changed under the same name).
2. **The base's bytes as checkout writes them**: `blob(git, repository, name, path)`, so `core.autocrlf`, `eol`,
   `working-tree-encoding` and smudge filters make the base what the person's file was - then `text::decode_text`, the
   rule `load_code` read the file by. A base read as stored marks every line of a CRLF checkout changed, and one not
   decoded every line of a UTF-16 file (`test_gutter` shows both).
3. **The diff on a worker**: `take_code_snapshot`, `text::diff(base, snapshot.text, ...)`, `make_code_changes`, and
   `publish_code_changes` for the snapshot's version - again once the version has moved and no diff is in flight.
4. **Unstaged and staged, two sources**: the index's base first, HEAD's second with a staged paint
   (`make_code_changes(..., paint)`), both in `code_editor_options_t::change_sources`. On a line both cover the first
   wins - a change not yet staged; a line only HEAD's covers is staged. When the two names are equal the second diff
   is skipped: there is nothing staged.

What others do: VS Code's quick diff compares with the index as stored (`git show :path`), its diff timed out by a
clock; Zed keeps the index's and HEAD's texts and marks hunks staged. Neither applies a smudge filter to the base, so a
git-lfs file shows its pointer as changed.

## Blame

**Which commit each line came from** - `git::blame(git, repository, path, revision, contents, flags, first_line,
line_count)`: `git --no-optional-locks blame --incremental --no-textconv --no-ignore-revs-file [-M] [-C -C] [-L
<first + 1>,+<count>] [--contents -] <revision> -- <path>`.

| Which version | How it is asked |
| --- | --- |
| HEAD's | no revision, no contents: the library passes `HEAD` |
| a revision's | its object name - a status's commit, a log entry's |
| the buffer's | `contents`: the buffer in the work tree's form, on top of HEAD (or of the revision) |
| the index's | `contents`: the index's blob as checkout writes it (`blob(name, path)`) |

- **Never neither.** Blame with no revision and no contents annotates the work tree's file on disk - its changed lines
  uncommitted - which is not what the person sees in an editor with unsaved changes; the library always names one.
- **A revision is an object name, never free text.** `--end-of-options` does not work with blame: it takes everything
  after it as revisions, `--` and the path among them ("bad revision 'g.txt'"). So a revision is checked as an object
  name at the repository's length before git starts, as a blob's is.
- **Contents are the work tree's form**, what save_code would write: git cleans them by the path's attributes as it
  cleans the file - a CRLF buffer and an LF one of an `eol=crlf` file blame alike - and a UTF-16 working-tree-encoding
  path wants UTF-16 with its mark: a UTF-8 buffer draws "BOM is required" and leans on git's fallback. The child's input
  is bounded at the contents' length, written by the process thread as git reads it, and closed after them. Lines in
  no commit come as `uncommitted`, with none of git's "External file (--contents)" author.
- **Its limit is silence, not time**: a blame of deep history can run well past `command_seconds`
  while its lines come the whole time, so it is killed only when it says nothing for that long
  (`process::set_stall_limit`, standing still while git waits for the app to take parts). Its whole answer is held -
  a range's commit is one an earlier line described - so past `COMMAND_OUTPUT_BYTES` it fails, as before.
- **Streamed.** git finds the most recent commits' lines first; `take_part` hands over what has been read since the
  last part while the request runs, each part whole by itself - its ranges' commits in it, a commit cited again
  described again - and `take` the rest at the end. The lines are read as they come by the thread that polls, under
  the context's lock: a header, a commit's tags the first time it is cited (author, mail, time and zone, the committer's
  four, summary), `previous`, and `filename` ending the entry; any other tag skipped, as git's page asks (`boundary`,
  `ignored`, `unblamable`). Measured by hand on a file of 50 000 lines and 60 commits: the first lines within tens of
  milliseconds, the whole in about a third of a second (not under quiet: a shape, not a record).
- **A stranger's date is unknown, never a failure** - the log's rule, by its one `_date`: blame prints "author-time 0"
  and "author-tz (unknown)" for a date git cannot read, 18446744073709551615 for a time past int64, and a stored zone
  of any digits (shown on 2.50.1). Each reads as time and zone 0 with `LOG_UNREAD_AUTHOR_DATE` or
  `LOG_UNREAD_COMMITTER_DATE` in `blame_commit_t::unread`, and so does a zone past `DATE_ZONE_MINUTES` or a date blame
  never printed; the contents' own lines have no date and no bit. Before, one such commit failed the blame of every
  line.
- **A range of lines** - the current line's blame - is `line_count` lines from `first_line` (0-based): `-L
  <first + 1>,+<count>`, two numbers the library formats, so git blames those lines alone and stops once they are found
  rather than walking history until every line of a large file is blamed. A count of 0 is the whole file (and a first
  line without a count is refused). A range starting past the file's end is git's failure in its words ("has only N
  lines"), never a hang; the lines answered keep the file's own numbers.
- **Followed across a rename** by default: an older range's `path` is the name the file had then. Lines moved within
  the file (`BLAME_MOVES`, -M) and from the other files of the commit (`BLAME_COPIES`, -C -C) are off, as in git; they
  cost a pass each. -C -C -C, any commit, is not offered: unbounded.
- **No program, no file the repository names**: `--no-textconv`, so no `diff.<driver>.textconv`
  program runs - a blame of the file's own bytes; and `--no-ignore-revs-file`, so `blame.ignoreRevsFile` is never
  opened - a device or a FIFO it names would grow or hold the blame (`/dev/zero` grew one to 529 MB in two reads). **The
  cost: a project's ignored revisions are not honoured** - a reformatting commit it lists keeps its lines - until
  (101 q3) reads them safely.
- **The work tree's .mailmap names the authors**, as the person's own blame shows them. A path the revision lacks - a
  new file - fails in git's words: status says so first.
- **An edit does not cancel it.** The app holds a blame against the version of the document it blamed and maps its
  lines through the edits since, as the change bar's ranges are; edited lines are the change bar's to show. It blames
  again on save, when HEAD moves, or when the typing has stopped - and `cancel` kills one still running.

What others do: Zed pipes the buffer's UTF-8 text to `blame --incremental --contents -` and reads it when it ends; VS
Code's own blame and GitLens use `--incremental`, GitLens `--contents -` for a changed file, read at the end and asked
again as the document changes. Neither streams, and a UTF-16 file's buffer goes to git as UTF-8.

## Log

**The commits that led to a revision** - `git::log(git, repository, revision, path, skip, count, flags)`: `git
--literal-pathspecs --no-optional-locks log -z --no-show-signature --encoding=UTF-8 --format=<ten fields>
[--topo-order] [--skip=K] [--max-count=N] (--follow | --no-follow) (<object name> | --all) -- [<path>]`.

- **Ten fields a commit**, each ended by a NUL - the last by `-z`'s: its name, its parents (none for a root, two for a
  merge), the author's and the committer's name, mail and time, the subject and the body. Read by count, as they come.
  `LOG_SUBJECTS` leaves the body out (`%b` not asked: nine fields): a history's rows, each body asked with `log(name,
  {}, 0, 1)` when its commit is shown.
- **Every stranger's field cut and counted, as it comes.** Each field is kept to its bound - a name or a mail
  `LOG_NAME_BYTES` (256), the subject `LOG_SUBJECT_BYTES` (1 KiB), the body `LOG_BODY_BYTES` (64 KiB), the parents
  `LOG_PARENTS_MAXIMUM` (64) - and what is past it is dropped from the held bytes before more are read, so no commit
  holds more than the bounds' sum. A field kept so sets its bit in `log_commit_t::cut` (`LOG_CUT_SUBJECT` and the
  rest), and the subject's and body's whole lengths are said (`subject_bytes`, `body_bytes`). A cut never splits a
  UTF-8 sequence: its lead goes with it; bytes that are no UTF-8 are cut where they are. A name past the repository's
  length is no field of this log's: refused in words, as before. **Before the cut, one
  commit past `COMMAND_OUTPUT_BYTES` held the log still**: its record could never be whole in what is held, git waited
  for parts to be taken, and none came - no failure, no answer (a 70 MiB subject, `test_log_cut`, shown red first).
  A commit's files are not among them - `--name-status` under `-z` makes the count vary - and come from
  `commit_changes(commit, parent)` when the person opens it (the history's reads, below).
- **Two settings would change what is read, and are pinned** (each shown on plain git first): `log.showSignature=true`
  writes what it checked of a signed commit ("No signature", shown with an SSH-signed one) into the output among the
  records - `--no-show-signature`; `i18n.logOutputEncoding` re-encodes subjects and bodies ("café" came back as
  ISO-8859-1's byte) - `--encoding=UTF-8`. Authors and committers through the work tree's .mailmap (`%aN`, `%aE`,
  whatever `log.mailmap` says): the project's word, as blame's are. A `mailmap.file` the config names is not read (one of
  the stops above). Color, decoration, notes and abbreviation reach none of the
  fields read.
- **A path's history follows renames only when asked** (`LOG_FOLLOW`, `--follow`: one file, git's heuristic, which a
  rename inside a merge can escape - and asked whole: with `--skip`, and with `--grep`, a following log answers nothing
  at all, shown on 2.50.1, so a page of it is refused in words); otherwise `--no-follow`, always - `log.follow=true` turns a single path's log into
  a following one by itself, a directory's too at the floor: v2.36.0's builtin/log.c:769-771 sets it for any single
  pathspec, where master checks the pathspec first (builtin/log.c:817-818); `--no-follow` exists at v2.36.0 - `--follow`
  has no PARSE_OPT_NONEG, and its callback clears both flags when unset (diff.c:5141-5153, 5522-5524).
- **A date is the time and the zone the commit was made in** (`author_zone`, `committer_zone`, minutes east of UTC):
  each date is asked as `%at %ad` under `--date=raw` (over `log.date`) - the time as the commit stores it, and git's raw
  date with its zone - and read by one `_date`, blame's rule. **A stranger's date is unknown, never a failure**: a
  commit written by `hash-object --literally` can store a date git cannot read (`%at` and `%ad` print nothing), a time
  past int64 (`%at` its digits whole, `%ad` "0 +0000"), or a zone of any digits ("+123456789", "+9999"), all shown on
  2.50.1. Each reads as time and zone 0 with `LOG_UNREAD_AUTHOR_DATE` or `LOG_UNREAD_COMMITTER_DATE` in `cut`, and so
  does a zone past `DATE_ZONE_MINUTES` (14:00, the farthest any place keeps) - never a wrong one. Before, one such
  commit failed the whole log in words. blame reads its dates by the same `_date` (Blame, above).
- **A path's history is git's simplified one, its parents rewritten**: with a path, `--parents` turns on git's parent
  rewriting, so each commit's `parents` are the nearest commits of the same history - what `log --graph -- path` joins.
  `%P` alone names the real parents, which such a page never shows: a commit that changed the path, its parent one
  that did not (shown on 2.50.1: `F | 61907fb` plainly, `F | d6837b3` rewritten), and `graph_rows` would keep a lane
  waiting for each. Under `--format`, `--parents` adds no output. `--full-history` is not asked: a history every merge
  of which is kept waits for someone to want it. **A followed history keeps the real parents**: under `--follow` git
  simplifies nothing, `--parents` or not (shown on 2.50.1: a file renamed between two edits, each commit's `%p` the
  commit before it that touched another file, with and without `--parents` and `--topo-order`), so `--parents` is not
  passed with `LOG_FOLLOW`, and `graph_rows` over a followed history joins nothing - every commit a `tip`, a lane each
  until the edge. An app shows a followed history as a list; the path's own history - which stops at the rename (its
  first commit there has no parent) - is the one that draws.
- **Pages from one tip**: the first page's revision - HEAD resolved - is its first commit's name; later pages pass that
  name again with `--skip`, so a ref moving between pages cannot shift them. A revision is an object name, never free
  text, as blame's.
- **A graph of the whole repository, pinned: `log_from`.** `LOG_ALL_REFS` asks `--all` afresh at every page, so a
  branch moved between two pages (a fetch, a commit in a terminal) skews the later ones. `log_from(git, repository,
  revisions, count, path, skip, count, flags)` walks the revisions given instead, on git's input (`--stdin`), so no
  count of them meets the argument limit. Each is held to an object name at the repository's length, never free text,
  and there are at most `LOG_REVISIONS_MAXIMUM` (10,000). An app takes every ref's object name from `refs` and HEAD's
  from status (what `--all` walks: the refs in refs/ along with HEAD), passes that same list for every page, and starts
  again from zero, the list and `graph_rows`' state, after a refresh. `LOG_ALL_REFS` and `LOG_FOLLOW` are refused with
  it.
- **Streamed, and held only as far as it is unread**: `take_part` copies the commits read so far out - at most
  `LOG_PART_COMMITS` (512) a part, the rest waiting for the next, so an app's work a part is bounded - and lets their
  bytes go (`take` gives the rest at the end, however many); past `COMMAND_OUTPUT_BYTES` unread, git waits for parts to be taken - back-pressure, never a failure - and
  `wait` on a log held so answers false at once: only taking parts moves it. A million commits is about 130 MB of
  output and never more than the bound in memory.
- **Its limit is silence, not time**: a log of 600 000 commits runs well past a second under a `command_seconds` of
  1, its bytes coming all the while, and is answered whole (`test_log_stream`).

## The graph

**Which lane each commit of a log sits in**, and the edges into, through and out of its row: `graph_rows(commits, count,
name_length, &state, rows, capacity)`. It is a pure rule over the parents `log` gives, git's own graph.c in kind:

- a commit sits in the leftmost lane waiting for it, and every other lane waiting for it ends there; with none waiting
  it is a `tip`, in the leftmost free lane or a new one;
- its first parent keeps its lane, so a branch's line stays straight;
- each other parent goes to a lane already waiting for that commit, else to a free or a new one;
- a root frees its lane, and free lanes at the right edge are dropped, so the graph narrows again.

A row is `{ column, above, into, through, below, parents, cut, tip }`, the lanes as bits of a `uint64_t`, none past the
lanes in use.

- **At most `GRAPH_COLUMNS` (64) lanes**, nothing allocated. A parent that would need a lane past them gets none: its
  row is `cut` (an app draws a stub), and when that parent comes no lane waits for it, so it is a `tip` in a lane of its
  own. The edge is said to be cut, and never drawn to a wrong lane. A tip with every lane in use sits past the edge, at
  `column` `GRAPH_COLUMNS`.
- **An octopus the log cut is cut here too**: a commit with `LOG_CUT_PARENTS` - parents past `LOG_PARENTS_MAXIMUM`
  that the log let go - has its row `cut` over the parents it kept, and each lost parent comes later as a `tip`.
- **A path's graph joins** because a path's log rewrites its parents to its own commits (Log, above): F's parent is the
  path's A, not the commit between them that touched another file, so no lane waits for a commit the page never shows
  (`test_log_path_parents`: one lane, nothing cut).
- **Page by page.** For a graph of the whole repository, ask the pages with `log_from` and one list of tips, the same
  for every page, and start again from zero after a refresh (Log, above). `graph_state_t` is the lanes open between two rows: a value of about 4 KiB, every unused byte zero,
  which an app copies and compares. It is carried from one page into the next, from the same tip and in the same order:
  ask the log with `LOG_TOPOLOGICAL`.
- **All or none.** Every object name is held to hex at the repository's length before anything is written; a name not
  of its form, a capacity below the count, or a bad length writes no row and leaves the state as it was. The work is
  `GRAPH_COLUMNS` comparisons a parent.

## The history's reads: a commit's files, a file's hunks between two revisions

What a history view shows for the commit lit, each a read for any handle, each answered in part past its bound and
never failed whole - a vendored tree's commit still shows something.

- **`commit_changes(context, repository, commit, parent)`** -> `changes_t`, taken and closed as `changes`. `changes`'
  own `diff-tree -r -z -M` (RENAME_LIMIT pinned) from `parent` to `commit`, every entry with its letter - added,
  modified, deleted, renamed and copied with `original_path` and the score, type changed. **Both are object names** at
  the repository's length, checked before either is an argument: a log's `name` and `parents[0]`. **A merge answers
  against its first parent** (`git show --first-parent`'s); combined diffs are left out. **An empty `parent` is a root
  commit's**: from the empty tree in the repository's object format. Past COMMIT_CHANGES_MAXIMUM (10,000) entries, or
  git's output cut at COMMAND_OUTPUT_BYTES after its last whole record (git killed), the rest are left out and
  `changes_t::more` says so; plain `changes` never sets it.
- **`hunks_between(context, repository, from, to, path, original_path)`** -> `hunks_t`, taken and closed as `hunks`, so
  the Changes page's own drawing shows it. `git --literal-pathspecs --no-optional-locks diff-tree -r -p` with `hunks`'
  every form flag (no color, external diff or textconv; three lines of context, none between hunks; `a/` and `b/`; the
  histogram; the indent heuristic; a submodule's one line), `--end-of-options <from> <to> -- [<original_path>] <path>`.
  Both object names; an empty `from` the empty tree. **A rename is asked by both paths**: with `original_path`, `-M`
  pairs them into one diff from the old name ("rename from" in its header); without it, `--no-renames`, and the new
  path is a whole addition (shown on git 2.50.1). A binary file is `binary` with no hunks. Past HUNKS_BETWEEN_BYTES (8
  MiB) of output git is killed and the answer is cut after its last whole hunk, `hunks_t::cut` set. **`whole_only` is
  always set**, and `side` means nothing: no apply door takes a commit's hunks into the index.
- A case lowers the three bounds (`_history_bounds`, internal) to reach each cut without a commit of ten thousand files.

## Refs

**Branches, remotes' branches and tags** - `git::refs(git, repository, flags)`: `git for-each-ref
--format=<nine fields> refs/heads refs/remotes refs/tags`, a line a ref, its fields split by NUL (a ref's name holds
no control character, a subject is one line): the name, the object's type and name, an annotated tag's peeled commit
(`%(*objectname)`), what a symbolic ref names (origin/HEAD), the mark of the branch checked out, the upstream, its
track, the subject.

- **The track is English, and read strictly** (REFS_TRACK, a walk a branch, asked for when shown): for-each-ref's
  `%(upstream:track)` comes from ref-filter.c's untranslated defaults - `msgs = { "gone", "ahead %d", "behind %d",
  "ahead %d, behind %d" }` (v2.36.0 ref-filter.c:27-37, master 37-47) - and the translated ones of
  `setup_ref_filter_porcelain_msg()` (v2.36.0 40-45, master 50-55) are asked for only by builtin/branch.c (v2.36.0:699,
  master:1053) and builtin/tag.c (v2.36.0:489, master:543), never by for-each-ref. Only those four forms and nothing are
  read; anything else fails in words, so a git that ever translated them would be refused, not misread.
- `%(ahead-behind:<ref>)` would count against any ref, but it is git 2.41's, above the floor.

## Worktrees

**Listed** by `git worktree list --porcelain -z`: NUL-ended fields, an empty one ending a worktree - `worktree`, `HEAD`,
`branch` or `detached`, `bare`, `locked` and `prunable` with their reasons, which may hold any byte but a NUL. A field
git adds later is skipped.

**Added and removed - writes**, the scope's only ones:

- `worktree_add`: on an existing branch (`worktree add -- <path> <branch>`), a new one (`-b <name> -- <path> <commit>`)
  or detached (`--detach -- <path> <commit>`); every free argument after `--`, so a path starting with '-' is a path,
  and a commit is an object name.
- **An existing branch is checked first** (`rev-parse --verify --quiet refs/heads/<name>`): git's add, given a branch
  name it does not have that one remote has, makes a branch tracking it - and neither `--no-guess-remote` nor
  `--no-track` stops that (each shown making one). The branch deleted between the check and the add is a window the
  library cannot close.
- git refuses in its words and leaves nothing: a branch checked out elsewhere, a new branch's name taken, a path that
  is there and not empty (its files untouched).
- `worktree_remove`: refused with modified or untracked files unless `WORKTREE_FORCE` - one `--force`, on the person's
  word - and refused when locked, whatever the flags.
- **No time limit**: a large checkout takes what it takes. Both are whole writes ("A write is never killed half-way",
  below): a cancel lets the answer go and git finish, and `close` and `destroy` wait. Only a crash of the app itself can
  leave a worktree's directory half checked out, with its `initializing` lock under `.git/worktrees/<id>`, and `git
  worktree prune` clears that. The library deletes nothing itself. The project's post-checkout hook runs on add, as in
  their own git, its input nothing.

What others do: VS Code's source control graph runs `git log` with a format of its own; its branch picker reads
for-each-ref's `%(upstream:track)` by English patterns, and its worktree view `worktree list --porcelain` without `-z`.
Zed's branch picker reads for-each-ref with `%(HEAD)` and the upstream. Here `-z` is everywhere a path can be, the
settings that would change what is read are pinned, a log's memory is bounded however long it is, and an add never
makes a branch it was not asked to.

## The index: hunks, stage, unstage and commit

**What a view shows** needs nothing new. Status names the blobs:
- the index's (`objects[1]`) against the work tree for what is not staged;
- HEAD's (`objects[0]`) against the index's for what is.

Each is asked with its path, in checkout's form, and `text::diff` runs between them, as the gutter does.

**What is staged a hunk at a time** must be said against the index's *stored* bytes, which differ from checkout's
under core.autocrlf, an `eol` attribute or a filter. A patch built over checkout's bytes fails on exactly those files.
So the hunks come from git, as `git add -p` asks them, and go back to `git apply --cached`.

- **`hunks(context, repository, path, side)`:** `git --literal-pathspecs --no-optional-locks diff [--cached] -p -- <path>`.
  - Every setting that would change the form is named by its flag: `--no-color --no-ext-diff --no-textconv -U3
    --inter-hunk-context=0 --src-prefix=a/ --dst-prefix=b/ --no-renames --diff-algorithm=histogram --indent-heuristic
    --submodule=short --no-relative`.
  - `--cached` compares the empty tree before the first commit, so the staged side needs no follow-up for an unborn
    HEAD.
  - The answer is git's header and each hunk's numbers and lines. A hunk's counts are checked against the lines it
    holds, and an empty line is a blank context's (`diff.suppressBlankEmpty`).
  - A second file is refused in words: hunks are asked of one file.
  - **`whole_only`** is set for a file new or deleted on that side, a submodule (mode 160000), a binary file, and a
    conflict (`diff --cc`, `* Unmerged path`). Such a path is staged or unstaged whole.
- **`stage(paths)`:** `git --literal-pathspecs add --pathspec-from-file=- --pathspec-file-nul`. The paths go on its
  input, so no count of them meets the argument limit. A deletion is staged too, and a conflicted file staged is marked
  resolved.
- **`unstage(paths)`:** `git --literal-pathspecs reset -q` with the same input. It works before the first commit too.
- **`apply_hunks(hunks, chosen)`:** `git apply --cached [--reverse] --whitespace=nowarn --no-ignore-whitespace -`.
  - The patch is the answer's header without its mode lines (a mode is staged whole), then each chosen hunk.
  - Each hunk's other side's start is moved by the hunks left out before it, as add-patch.c reassembles.
  - `--reverse` takes a staged answer's hunks back out of the index.
  - **If the index moved since `hunks` was asked**, git refuses ("patch failed: <path>:<line>") and the index stays as it was:
    a hunk is never staged over what the person staged meanwhile in their terminal.
- **`apply_lines(hunks, choices)`:** the same command and header, with lines of hunks chosen (`line_choice_t`: a
  hunk's index and indices into its `lines`, split at '\n', a "\ No newline" line counted).
  - **Staging**, an unchosen '-' stays as context (the line stays in the index) and an unchosen '+' is left out.
    **Unstaging**, the other way round: an unchosen '+' stays as context (still staged) and an unchosen '-' is left
    out. Each hunk is counted again, and the side git does not match is moved by what every hunk before it no longer
    changes. A hunk with no line chosen is not in the patch.
  - **A '+' staged without the '-' it replaced leaves both lines in the index.** That is git's own outcome, not a
    refusal: the person chose an addition, and the old line stays until its '-' is chosen too.
  - A "\ No newline at end of file" line goes with the line it follows. A choice that would leave one before another
    line of its side is refused: the last line's missing newline is staged with that line or not at all.
  - Every '-' and '+' of a hunk chosen gives the index `apply_hunks` of that hunk gives.
  - Refused in words before git starts: a `whole_only` or binary answer, no line chosen, a hunk or line past the
    answer's, out of order or twice, a context or "\" line chosen, the newline's rule, an untrusted handle.

- **`commit(message)`:** `git commit --file=- --untracked-files=no`, with the message on its input as typed.
  - git's cleanup for a message from a file applies (`whitespace`, or commit.cleanup's), so a `#` line stays.
  - The author, the committer and signing are git's own.
  - The project's hooks run, as in their own git. A hook that refuses is said in its own first line.
  - git refuses in its words for an empty message, no identity, or `index.lock` held.
  - **Nothing staged** is said on git's output, after the status it shows, with nothing on the error stream. So the
    output's **last** line is the answer's words: "nothing to commit", or "no changes added to commit". The first is
    "On branch ...", shown by hand.
  - The new commit is status's to say.

**Every write here is refused on an untrusted handle**, in words, with no git started. The stops that make an
untrusted read safe change what a write does:
- with its own clean filter neutralised, `add` would store a git-crypt file's plaintext;
- its hooks would be skipped unseen;
- its config could name a signing program.

Reads, `hunks` among them, run untrusted with the stops. The writes have no time limit, like a worktree's, and the
person's own git holding `index.lock` is an answer in git's words.

What others do: `git add -p` itself asks `diff-files -p` and gives the chosen hunks to `apply --cached`, which is the
shape here.

## Branches and the stash

```cpp
git::switch_to(git, repository, string("feature"));                         // git switch --no-guess --end-of-options feature
git::switch_to(git, repository, string("1a2b3c4"), git::SWITCH_DETACH);      // git switch --detach ...
git::create_branch(git, repository, string("fix"), {}, git::BRANCH_SWITCH);  // git switch --no-track --create fix
git::create_branch(git, repository, string("topic"), string("origin/topic"), git::BRANCH_TRACK | git::BRANCH_SWITCH);
git::stash_push(git, repository, string("before the rebase"), git::STASH_UNTRACKED);
git::stash_apply(git, repository, 0, git::STASH_POP, entry.object_name);      // git stash pop --index stash@{0}, if it is still that entry
git::stash_list(git, repository);                                             // take(..., &stash_list)
```

Each write is taken with `take(git, request, &refused)`: true, or false and `error()` in git's words, the error stream's
first line, else the output's last. A switch, a stash pushed and a stash applied also answer more, each with its own
`take`: a `switch_t`, a `stash_made_t`, a `stash_apply_t` (below). The plain `take` still answers them, true for none. Each is **trusted-only**, since a switch and a stash run the project's
`post-checkout` hook and its filters, and a branch's `reference-transaction` hook. Each is refused for an untrusted
handle before git starts. The list is a read, on any handle.

- **Names** go after `--end-of-options` (or as `--create`'s value), so a name beginning with `-` is never read as an
  option. A name is at most `BRANCH_NAME_BYTES` (255) with no zero byte, refused here; git checks the rest itself, in
  its words: "'-x' is not a valid branch name", "a branch named 'x' already exists".
- **A switch** goes to a local branch alone: `--no-guess` keeps git from making a branch silently from a remote's of
  that name. A branch made from a remote's is `create_branch` with `BRANCH_TRACK` (`--track=direct`), the person's
  word. "-" is git's own previous branch (`@{-1}`), even after `--end-of-options`.
- **A switch's answer is a `switch_t`**, so an app never reads git's sentence. The switch (and `create_branch` with
  `BRANCH_SWITCH`) runs under `LC_ALL=C`, and the library reads two of git's fixed sentences from its error stream:
  - "Your local changes to the following files would be overwritten" is `local_changes`: the app offers "Stash and
    switch";
  - "untracked working tree files would be overwritten" is `untracked_overwritten`: a stash with `STASH_UNTRACKED`
    takes them;
  - every other refusal (a name gone, a branch checked out in another worktree, a lock) is `failed`, git's words kept.

  HEAD and the changes are kept on each. Shown, git 2.50.1: both sentences, from `switch` and from `switch --create`,
  each exiting 1. The files are not parsed out of the words.
- **The stash:**
  - `stash_push` is `git stash push`, with `--include-untracked` under `STASH_UNTRACKED` and the message as one
    argument. **Nothing to save is no failure**: git says "No local changes to save" and exits 0.
  - **A push's answer is a `stash_made_t`**: `made`, and the stash's commit (`object_name`), read as `refs/stash`
    before and after the push (`git rev-parse -q --verify`, two reads either side of the whole write). So an app names
    where the work went, and the name is held to hex at the repository's length.
  - `stash_apply` is always `--index`, so the index's part goes back to the index. `STASH_POP` drops the entry once it
    applies cleanly.
  - **An apply's answer is a `stash_apply_t`.** A failed apply is followed by `git ls-files -u -z`: any line is
    `conflicted` (status shows the conflict), else `failed` in git's words. It is decided by an exit code and a read,
    never by words. `kept` says the entry is still there: always after an apply, and after a pop that did not apply
    cleanly, as git keeps it.
  - **An entry is named by its commit**, since its index moves (a stash made in a terminal since the list was read).
    `stash_apply`'s `expected`, an entry's `object_name` from the list, makes the library read `stash@{index}` first; an
    entry that is another is `changed`, with nothing run.
  - There is no drop of an entry by itself.
  - `stash_list` is `-z --max-count=1001 --format=%gd%x1f%H%x1f%ct%x1f%gs`, each record ended by a zero and read strictly:
    the index, the entry's commit (hex at the repository's length), the time, and the subject last, since a message may
    hold the separator. At most `STASH_LIST_MAXIMUM`
    (1,000) are kept, newest first, and `more` says when there are older ones.

**A write is never killed half-way.** Every write the library makes is a whole write: stage, unstage, `apply_hunks`,
`apply_lines`, `commit`, `create_branch`, `switch_to`, `stash_push`, `stash_apply`, `worktree_add` and
`worktree_remove`. Each takes a lock file (`index.lock`, a ref's) and renames it into place, and a switch, a stash or a
worktree changes files in steps besides. A kill is SIGKILL to the process group, which git cannot catch, so a write
killed between the lock and the rename would leave `index.lock`. Every later git command in the repository would then
be refused until a person removed it by hand. A switch killed half-way would leave a tree that is neither side's. So:
- there is no time limit, no stall limit, and no output bound: past `COMMAND_OUTPUT_BYTES` its words are cut, never it;
- `cancel` lets its answer go at once (the handle is gone) and lets git run on to its end. `done`, `wait` and
  `unfinished` read its output on, so git never blocks on a full pipe, and let it go when it exits;
- `close` and `destroy` wait for it before killing anything else, **with no bound**. A project's `post-checkout` hook
  that hangs keeps them waiting, which is the honest cost of never leaving a tree half-switched;
- **`unfinished(git)`** counts the whole writes still running, cancelled ones among them, and is cheap on any thread.
  `unfinished(git, repository)` counts one repository's, so an app holds a second write of that repository (a switch
  while its pull merges) and not of another of the same context; quit and destroy still ask the context's.
  An app that wants to keep drawing while one finishes asks it each frame. It holds its quit (or its closing of a
  repository) while the count is above 0, says so ("Finishing the switch…"), and calls `destroy` at 0. Calling
  `destroy` or `close` earlier is safe: they wait, and never kill.

**A read is still killed when let go**, and that is safe: every read passes `--no-optional-locks` (status, diff, log,
blame, refs, the stash list and the rest), so git takes no lock to leave behind.

The case `test_whole_writes` lets a switch go three ways while its `post-checkout` hook sleeps a second: cancelled
(counted by `unfinished` until it ends), the context destroyed, and its repository closed. Each time the switch
finished: HEAD on the branch, the hook's mark left, and no `index.lock`. Then a commit whose `pre-commit` hook sleeps
is cancelled at once: `unfinished` counts it, and after it the commit is there and no `index.lock` is left.

## Sync: fetch, pull and push

**What the remote has, and the branch brought level with it** (slice 2). `git::fetch(git, repository, remote)`,
`git::pull(git, repository)` and `git::push(git, repository, remote, flags)` are requests, taken into a `sync_t`.
**Each is trusted-only**, refused for an untrusted handle before anything starts (Trust, above). The untrusted
handle's `GIT_ALLOW_PROTOCOL=no_protocol` stays as the second wall.

- **A refusal is an answer.** `take` is true with `sync_t::refusal`, one of `sync_refusal_t`:
  - `detached` and `no_upstream`: read before anything reaches the remote;
  - `diverged` (pull): ahead and behind both;
  - `rejected` and `remote_rejected` (push): push's `--porcelain` flag and summary, the remote's reason in `words`
    with the last `remote:` line;
  - `credentials` and `unreachable`: the two that no machine form says. They are read from the network part's own
    words in the C locale, by two short marker lists in rules.cpp. A miss is `failed`, never a wrong refusal, and the
    words are kept either way;
  - `stalled`, and `failed` with git's words.

  `take` is false only where the request failed as a request: git not started, a room refused, a form not git's.
- **The branch after** comes with every answer, refused or not: `branch`, `upstream`, `tracked`, `ahead` and
  `behind`, read by `for-each-ref`'s `%(upstream:track)` (the form `refs` reads). The app draws "↑2 ↓0" from it.
- **A remote named is one of the repository's own**, its exact name, checked against `git remote` before anything
  starts. A URL, a path, or a name it does not have is `failed` in words, so a transport string never reaches the
  command line. With none given, a fetch is git's own choice (the branch's remote, else origin). A pull fetches the
  branch's upstream's remote. A push goes to its upstream, and with `PUSH_PUBLISH` and no upstream, to the remote
  given (else origin) under the branch's own name, with `--set-upstream`.
- **What a fetch moved:** the remote-tracking refs and tags are read before and after (`for-each-ref`) and compared:
  `added`, `moved`, `removed`. This is not `fetch --porcelain`, which is git 2.41's, above the floor. At most
  `SYNC_CHANGES_MAXIMUM`, with `more` past it. **A read that passed its bound gives no changes and `more`**: never a
  comparison of half a list. A push's change is its one ref.
- **Pull is fast-forward only**: the upstream's remote is fetched, then `git merge --ff-only --no-edit @{upstream}`
  when the branch is behind and not ahead. Ahead and behind both is `diverged`, and nothing is merged.
- **A push names its refspec**, `refs/heads/<b>:<the upstream's ref>`, so `push.default` and push refspecs never choose
  what goes. It never forces. The two names come from git's own output, held to no bound: a refspec past its room
  (`2 * BRANCH_NAME_BYTES + 63` bytes) is `failed`, in words, before anything starts. A push never goes by a cut name.
- **No prompt ever blocks.** No terminal is the child's, and `GIT_TERMINAL_PROMPT=0`. `GIT_ASKPASS` is set empty,
  which stops git's askpass chain (GIT_ASKPASS, then `core.askPass`, then SSH_ASKPASS) before any program. SSH_ASKPASS,
  SSH_ASKPASS_REQUIRE and DISPLAY are taken out, so ssh's own prompt fails too. The person's credential helper and ssh
  agent still answer. A credential none of them gives is `credentials`, at once. There is **no askpass relay**, by
  design: a secret never passes through pyco base or the app, which never asks for one, holds one or hands one on.
- **The network part is stopped, never killed half-way.** `cancel`, `close` and `destroy` send its group SIGTERM; git
  removes its lock files and its temporary pack on it. A kill comes only once `SYNC_STOP_GRACE_SECONDS` (5) have
  passed, and close and destroy wait at most that long. A cancelled fetch leaves the refs it had not updated as they
  were, and **a cancelled push may have reached the remote**: fetch to see.
  - There is no time limit; a stall limit of `SYNC_STALL_SECONDS` (120) applies, since `--progress` writes about once
    a second while bytes move. Past it the sync is `stalled`.
  - Pull's merge is a whole write: `unfinished` counts it, and nothing kills it.
  - The reads around them are killable, since none takes a lock.
- **Bounds:**
  - The network part's error stream is read as it comes. Progress lines (ended by `\r`) are kept apart, the newest one
    only, escaped, at most `SYNC_PROGRESS_BYTES`. `git::progress` hands it over with its percent, and the request's
    `stage` - `checking`, `network`, `merging` (pull's merge) or `finishing` - the library's own word, never read from
    git, so an app says "Merging..." where the network part's last line would still read "Receiving objects 100%".
  - Every other line is kept last, in a ring of `SYNC_WORDS_BYTES`, escaped and cut at 1 KiB a line: a failure is said
    last, after the progress. A refusal's `words` are its last `fatal:` or `error:` line, else its last line.
  - Push's porcelain is read for 64 lines at most, a line past 4 KiB being no form it reads. A remote's name is at
    most `BRANCH_NAME_BYTES`, with no zero byte.

**Remembered, not shown**:
- git removes its locks on SIGTERM inside its ref-update window;
- the askpass chain stops at an empty `GIT_ASKPASS`;
- push's porcelain strings are the same on git 2.38.

So the cancel is shown only early in the network part: the upload-pack stopped before it served, no lock left, and
the next fetch working.

The case `test_sync` runs against a bare repository in the suite's scratch, a plain path remote (git's local
transport), with no network:
- fetch, both with nothing new and with a commit pushed by another clone;
- a remote that is not the repository's own;
- pull fast-forward and diverged;
- push rejected, pushed, refused by the remote's `pre-receive` hook, and published;
- no upstream and detached;
- a fetch cancelled while its upload-pack sleeps;
- untrusted, refused before anything starts.

`test_sync_rules` checks the porcelain parse, the two marker lists on canned lines, the words, the error stream's
split, the refs compared and the branch's line.

## The operation in progress: abort, continue and skip

A merge, a rebase, a cherry-pick, a revert or `git am` that stops on a conflict leaves the repository between two
states. **`status_t::operation`** says which, read with every status, and `operation_abort`, `operation_continue` and
`operation_skip` end it or move it on.

**The read.** git reports this state in no machine-readable form: `--porcelain=v2` leaves it out, and the long form
says it in the person's language. So it is read as git's own status reads it (`wt-status.c`, `wt_status_get_state`),
from files in the worktree's own git directory (`git_directory`), in this order:

1. `rebase-merge/` (a rebase on the merge backend), or `rebase-apply/` with
   `rebasing` (the apply backend). `MERGE_HEAD` beside it is a rebase stopped in one of its merges (`in_merge`).
2. `rebase-apply/` with `applying`: `git am`.
3. `MERGE_HEAD`: a merge.
4. `CHERRY_PICK_HEAD`, then `REVERT_HEAD`.
5. With none of those, `sequencer/todo`'s first command (`pick` or `revert`): a sequence between two of its steps.

A rebase's `step` and `steps` are `msgnum` and `end` (`next` and `last` for `rebase-apply/`); its `head_name` and `onto`
are its own files'. There is no "interactive": git writes `rebase-merge/interactive` for every rebase on the merge
backend, `-i` or not, so it tells nothing. `REBASE_HEAD` outlives a finished rebase, so it is never the state; it is a stopped rebase's
`incoming`. A stash applied with conflicts leaves no state at all: `none`, with status's unmerged entries, each resolved
alone.

**Every file is a stranger's.** The git directory is wherever a `.git` says, and the read is made for an untrusted handle
too. So:

- each file is read with `filesystem::read_beneath`: through no link, a regular file alone, and bounded (a count's 32
  bytes, an object name's file 4 KiB, `head-name` 1 KiB, `sequencer/todo` 1 MiB);
- why a file was not read is `read_beneath`'s answer (`read_failure_t`), and a fact of the tree is logged nowhere;
- each value is held to its form before it is answered: an object name is hex at the repository's length, a count is
  digits within `UINT32_MAX`, and a `head-name` is `refs/...`, its control bytes escaped as `\xNN` and cut at
  `OPERATION_NAME_BYTES`;
- **presence decides the state**, as git's own `stat` does: a FIFO, a folder, a link, a file past its bound or one the
  person may not read (a root-run git's) at `MERGE_HEAD` is a merge, and a file not of its form answers by its presence
  alone, its value left empty. A FIFO's open never waits. Only absence is absence;
- **a fault is no state**: a refused room or a read that failed fails the status as a request, in words ("the operation
  in progress could not be read: ..."), never a state that is not there - and an operation's door fails the same way.

**The writes.** `operation_abort`, `operation_continue` and `operation_skip` run `git <merge | rebase | cherry-pick |
revert | am> --abort | --continue | --skip` in the repository's root.

- Each names the operation it acts on, and the state is read again first. **Another operation in progress, or none, is
  `changed`, and nothing runs**: a button drawn for a merge never aborts a rebase started since in a terminal.
- Each is a whole write (never killed, counted by `unfinished`, waited for by `close` and `destroy`) and trusted-only.
- **No editor is ever started.** Their environment carries `GIT_EDITOR=:` and `GIT_SEQUENCE_EDITOR=:`: `:` is git's own
  "no editor", and `GIT_EDITOR` outranks `core.editor`, `VISUAL` and `EDITOR`. A continued merge commits git's prepared
  message, "Merge branch 'x'", its commented conflict list stripped as an editor's session strips it. (`git commit
  --no-edit` would keep that list: it cleans up whitespace alone.) A rebase's or a pick's step takes its commit's own
  message; a reword or a squash takes it unedited.
- **Before continue, two reads decide what git would refuse**, by exit codes and never by words: `git ls-files -u -z`,
  where any line is `unmerged`; and for a cherry-pick, a revert or am, `git diff --cached --quiet HEAD`, where no
  difference is `empty` (skip the step, or commit it empty in the person's own git). A rebase's step that comes out
  empty is dropped by git itself.
- A merge has no skip: `no_skip`.
- **`after`** is the state once the write has ended. A rebase or a sequence that went on and stopped at a later step's
  conflict is `stopped`, with `after` naming the new commit and step and `words` git's. Any other refusal of git's is
  `failed`, in its words.

## A conflicted file's side, or its markers again

`conflict_checkout(context, repository, paths, count, side)` runs `git --literal-pathspecs checkout <--ours | --theirs |
-m> --pathspec-from-file=- --pathspec-file-nul`, the paths on its input by `stage`'s rules.

- **`ours` and `theirs`** take a whole side: for a conflict the markers cannot resolve (a binary, a link, a
  modify/delete), or a whole file chosen at once.
- **`markers`** puts back the conflict a wrong choice resolved. git keeps a resolved conflict's three versions
  (resolve-undo), so this works after the file was staged too, and leaves it unmerged again.
- **It marks nothing resolved.** After `ours` or `theirs` the file is still unmerged, and the app stages it (`stage`),
  as the person's "accept" does.
- **It replaces each path's working file**, the person's edits inside a conflicted file included, so an app asks
  before it calls.

**Every path is checked before anything runs, never left to git.** Given a path in no conflict, git replaces it from
the index and throws the person's edits away, with exit 0 (shown, git 2.50.1). So two reads come first: `git ls-files
-u -z`, and for `markers` also `git ls-files --resolve-undo -z`. **The first path that fails refuses the whole
request**, with nothing run:

- `not_unmerged`: a path in no conflict, or for `markers` one with no conflict to put back;
- `no_side`: a modify/delete whose chosen side deleted the file.

The check and the write are two moments: a state the person's own git changed between them is git's answer, in its
words (`failed`). It is a whole write and trusted-only.

## The conflict marker size of a path

**The size of the markers git's merge writes into a path**, as git resolves its `conflict-marker-size` attribute -
`git::marker_sizes(git, repository, paths, count)`, one `git --no-optional-locks check-attr -z --stdin
conflict-marker-size`, the paths on its input (never an argument: no count meets the argument limit). Its answer is
what `text::conflict_options_t::marker_size` takes, so a file whose attributes widen its markers shows its regions.

- **Where git reads it**: the work tree's `.gitattributes` files (the index's where one is not checked out),
  `info/attributes` and `core.attributesFile`, an attribute macro expanded.
- **A read, on any handle**, with the stops. check-attr runs no program: attribute files hold no include, and a macro
  only names other attributes. A repository's own `core.attributesFile` may name any file; one that never ends (a FIFO)
  ends with the command at `command_seconds`. git refuses an attributes file of 100 MB or more and skips a line past
  2048 bytes (attr.c; read, not shown).
- **The value by git's own rule** (merge-ll.c's `ll_merge_marker_size`: `atoi` of the value, 7 where that is not above
  0; read, not shown): `unspecified` - no attribute - is 7; `set` with no value, `unset`, no number, 0 or below is
  `not_a_size`, 7; a number from 1 to `text::CONFLICT_MARKER_SIZE_MAXIMUM` (64) is `sized`. **Past the cap is
  `too_large`, size 0, and no region is looked for**: a marker line a gigabyte long is never searched for, and a number
  past `int` - C's undefined `atoi` in git - is never guessed at. An app says so where the regions would be.
- **The value is a stranger's**, kept to say it: its first `MARKER_SIZE_VALUE_BYTES` (32), control bytes and bytes that
  are no UTF-8 escaped as `\xHH`, a `\` doubled - as git's words are - and `value_cut` when there was more.
- **The answer is checked against the ask**: a record a path, in the order asked, each path the one asked byte for byte
  (check-attr gives a path back as it was given). A record for a path not asked, out of order, another attribute, more
  or fewer records than paths, or a record cut short fails the request in words - never an answer indexed with.
- **A path outside the work tree** fails the request in git's words ("is outside repository"); no path, an empty one or
  one holding a zero byte is refused at the door, nothing started.

## Ignore sources

**git's two ignore files beyond the per-directory ones**, read as git reads them, for the walk's `extras` -
`git::ignore_sources(git, repository)`, three short commands in turn: `git config -z --show-origin --path --get
core.excludesFile`, `git config --bool --get core.ignorecase`, `git rev-parse --path-format=absolute --git-path
info/exclude` (one call cannot carry both settings: `--bool` across the two fails on the path, and without it the
boolean comes back as written, "yes" - git's boolean rule would be a second copy).

- **Which, and in what order** (dir.c's `setup_standard_excludes`, v2.36.0:3247-3264, master:3500-3517): core.excludesFile
  is added first and info/exclude after it, and a later file outranks an earlier one (master dir.c:1637-1639, the lists
  walked last first). `list_ignore_extras` hands them highest first - info/exclude, then core.excludesFile - as
  `walk_description_t::extras` takes them.
- **info/exclude is the common directory's**, a linked worktree's too, as `rev-parse --git-path` gives it.
- **core.excludesFile as git resolves it**: `--path` expands `~`; a relative value is the work tree's root's (git
  changes to the top before it reads); the last value wins; `excludes_file_origin` names the configuration file that set
  it. Unset, git's documented default, from the app's environment (path.c's `xdg_config_home`, v2.36.0:1517-1537,
  master:1544-1564): `$XDG_CONFIG_HOME/git/ignore` when that is set and not empty, else `$HOME/.config/git/ignore`.
- **Read following links**, as git reads these two: `add_patterns_from_file_1` passes no flags (v2.36.0 dir.c:1210,
  master:1323), and `PATTERN_NOFOLLOW` is the per-directory files' alone (master:1779) - a dotfiles
  `~/.gitignore_global` is a link. **Nothing at 100 MiB or more** (IGNORE_MAXIMUM_BYTES; master's
  `PATTERN_MAX_FILE_SIZE`, dir.c:44 and 1220 - v2.36.0 has none), refused from its size before a byte is read. A file
  that is missing or cannot be read has no rules, as git skips it (`access_or_warn`).
- **core.ignoreCase is the repository's own** (`git init` writes true on macOS): both files are parsed with it and the
  answer carries it, for the app to give `walk_description_t::rule_options` - the per-directory files are the walk's
  to read, and a walk matching them otherwise disagrees with git (shown).
- **Asked again** when either file changes - the app's watcher watches both, missing or not - when
  `excludes_file_origin` or `<common>/config` changes, and at each status refresh, about 20 ms, so a value set in a
  configuration file nobody watches (the system's, an include) is seen then.

## Tests

`pyco-git-tests` asks the rules that need no git on bytes of its own - the version's words and the floor, rev-parse's
lines, blame's quoting undone, the environment's removals and pairs - and then git itself, on fixture repositories it
makes: create at the floor and refused below it (a fake `git` printing "git version 2.35.0"), for a program that names
no version, one that cannot be started, and no git on PATH; open from a root, a subdirectory, a linked worktree, a
submodule and a SHA-256 repository, and refused outside a work tree, at a bare repository and in a `.git` directory; and
a hook's environment - `GIT_DIR`, `GIT_WORK_TREE`, a malformed `GIT_CONFIG_PARAMETERS`, a `GIT_CONFIG_COUNT` with no
pair - each first shown to change what plain git answers, then not reaching the library's. Status: the parser on byte
fixtures (every record and header, a copy, an initial and detached HEAD, a SHA-256 repository's names, and fifteen
records each wrong in one place), then live - a staged rename, a change, a name with an é and a newline, untracked files
in a new directory, a conflict's three stages, a submodule changed inside, an upstream it is ahead of and a stash, a
repository with no commit - and the index left unwritten where a plain status writes it. The request model: take before
the answer, done polled, a parse on a jobs context's worker, a cancel running and answered, requests left to destroy.
Blobs: the header's rule and an object name's on bytes of its own; then live - text, bytes with a NUL and CRs and no
final newline, an empty and a one-byte blob, 3 MiB, two in flight taken out of order, missing (error() untouched), a
tree and a commit refused, names refused before anything is written, either case, a cancel in flight, the child killed
while idle and in the middle of an answer (held back at its bound inside a 16 MiB blob), 16 MiB through done() alone, a
close in flight, a blob past `blob_bytes` with the asks behind it answered, a destroy with blobs asked, a SHA-256
repository; as checkout writes them, an `eol=crlf` attribute's and a smudge filter's bytes against the same objects as
stored; and two threads framing one child. Entries: ls-tree's and ls-files' records on bytes of its own, then a file, the
index, a conflict's stages as status says them, a directory, a submodule's commit, a wildcard and a ':' read literally,
a revision "-x", asked with a status's own strings, and parsed on a worker. Views: a revision, a path, a
path-form blob's path and name and a raw blob's name, each cut from a longer string, answered as their lengths say.
Changes: the raw records on bytes of its own, then live - a change, an addition, a deletion, a rename exact and close,
a file become a link, a directory's and a ':' path's alone, the index's staged change and rename, a revision "-x",
`diff.renameLimit=1` first shown to cost plain git the rename, a worker's parse - and a submodule moved, listed
unstaged by status and staged by changes, as plain git lists it; with `ignore = all`, the staged move left out of
changes and still in status, and the unstaged one left out of status - each as plain git does. Blame: the incremental
form on bytes of its own - every tag, a commit cited again by name, a quoted path, tags skipped, the contents' own line,
read whole and a byte at a time, parts each whole, and lines git never writes refused - then live: HEAD's, across a
rename, a quoted name, the buffer's with a line added and lines gone, the index's, .mailmap, ignored revisions not read, a
revision by its name and anything else refused, a path HEAD lacks, -M against a swapped block, a 5 MB buffer, parts
while it runs, a cancel mid-run, CRLF and UTF-16 contents (a UTF-8 buffer first shown to draw git's error), and parts
taken on a second thread. Log, refs and worktrees: their records on bytes of their own - a merge and a root, every
track form and a translated one refused, a locked reason of two lines - then live: a log through .mailmap, pages from
one tip with a commit made between them, a rename followed with LOG_FOLLOW and not without it under log.follow, a
signed commit under log.showSignature and an ISO-8859-1 output encoding (each shown on plain git first), every ref's
commits; 600 000 commits from fast-import streamed under a `command_seconds` of 1; refs of a clone - ahead, behind,
gone, peeled, symbolic, the same ahead as status's; worktrees added on a branch, a new one and detached, a remote's
branch refused (plain git first shown to make one), git's refusals leaving nothing, removes clean, dirty, untracked,
forced and locked, and one prunable. Ignore sources: git's default from the environment's two values and
`--show-origin`'s answer on bytes of their own; then live, a walk given the two sources and the carried
core.ignoreCase agreeing with `ls-files --cached --others --exclude-standard` - info/exclude's `!keep.log` over
core.excludesFile's `*.log` - and one given the other case not; `~` and its origin, a relative value, a link
followed, a missing file, a sparse 100 MiB one refused, a linked worktree's exclude, a worker's parse. The gutter, end to end: an `eol=crlf` file and a UTF-16
working-tree-encoding one, edited on one line, marked on that line - and on every line as stored, or undecoded. The stall limit's own cases are the process
module's (`process_stall`); in this suite, a stall driven under a `command_seconds` of 2 s - a stand-in git whose
cat-file's input is held by a sleeper once a flag is set, killed with the cat-file's group, and the blob answered once
the flag is gone - and a child idle past the limit alive and answering, the limit cleared while nothing is asked. The
stops, each first shown seen by the fixtures' own git: a partial clone's lazy fetch - its upload-pack's
mark - and what a lacking blob, tree and blame answer; a textconv program's mark and an `ignoreRevsFile` FIFO at blame;
a `mailmap.file` FIFO at log; a submodule's fsmonitor at status; a hook in a `NUL` directory; git's error line's ESC
bytes escaped.
The thread sanitizer's gate runs the suite after the core suite (`cmake -P tests/tsan/check.cmake`, its probe reported first).

**Its git runs on a configuration of nothing but the suite's own**: `HOME` and
`XDG_CONFIG_HOME` in its scratch directory, `GIT_CONFIG_GLOBAL=/dev/null`, `GIT_CONFIG_NOSYSTEM=1`,
`GIT_ATTR_NOSYSTEM=1`, `GIT_CEILING_DIRECTORIES` at its scratch root, fixed identities and dates; fixtures by `git init
-q -b main --template=`, a submodule's with `-c protocol.file.allow=always`. No git of at least 2.36 on PATH fails the
suite in words.

## Windows

The library is the process module's, whose Windows half is written and not run, and so is this on Windows: paths from
Git for Windows come as `C:/...`, which discovery takes as absolute; the suite's fixtures use POSIX's `setenv` and shell
scripts, and are the first Windows build's to port.
