# Running other programs

`pyco::process` runs other programs: a language server, git, a build, `rg`, and later a
terminal's shell and agents. It is a platform service, like `filesystem`. pyco base takes it on
because SDL's process cannot serve these: it has no process group (`setsid` only in its
background mode), it kills one pid, and it has no pseudo-terminal.

| Step | What | State |
| --- | --- | --- |
| 1 | The context and its thread, spawn, exit, timeout, wait, release | built |
| 2 | Pipes: the reader and writer, backpressure, the wake on data | built |
| 3 | Stopping a group gracefully, descendants shown gone | built |
| 4 | The pseudo-terminal | built |
| 5 | Linux and Windows, written and not run: 5a the seam and the rules that need no kernel, tested here; 5b Linux; 5c Windows | 5a built; 5b and 5c written and read, never compiled |

## The model

- **A context runs programs; one thread a context watches them.**
  - `process::create({.allocator, .name, .maximum_processes})` makes the context and starts its
    I/O thread, named `"<name> processes"`.
  - `process::destroy(context)` kills every group, reaps every child and joins the thread.
  - On macOS the thread sleeps in a kqueue. `EVFILT_PROC` tells it each child's exit, and
    `EVFILT_USER` the context's end or a deadline come sooner.
  - **Deadlines are times**: a spawn's timeout, stop's grace and a stall limit's silence are moments
    kept in the child's record, and the thread sleeps until the earliest (kqueue's timeout here; a timerfd on Linux,
    the IOCP's wait on Windows). One bookkeeping for every platform.
  - Not a jobs worker: a read that blocks for a program's whole life would park one, and the
    pools are for compute.
  - Not a thread per program: that is three or four threads each, and stopping one means
    unblocking a read on another thread.
- **The thread never calls the app's code.**
  - It records how each child ended under the context's lock, and calls `application::wake()`.
    The app finds the answer with `exited` or `wait`. The child is reaped at `release` (below).
  - This is the reload's handoff (`docs/ui.md`).
  - **No `SIGCHLD` handler is installed.** A library takes no process-wide signal, and the thread
    hears each exit by itself.
- **Every call is safe from any thread**, under the context's lock.
  - `create` and `destroy` belong to one thread, as a jobs context's do.
  - `wait` blocks: it is for the main thread or a thread of the app's own, **never a jobs
    worker**, which it would park.
- **A context needs no application.** Its wake is nothing before `application::init`, so tests
  and tools use it with no loop.
- **Handles**: `process::context_t`, and `process::process_t` for each program it runs. Both are
  generational handles, and a process carries its context's id, so one used with another
  context is nothing there.

## Spawning

```cpp
const char *arguments[] = {"git", "status", "--porcelain=v2", "-z"};
process::process_t child = process::spawn(context, {.arguments = arguments, .argument_count = 4, .directory = root});
process::exit_t result = {};
if (process::wait(context, child, 10.0, &result) && result.code == 0) { ... }
process::release(context, child);
```

- **argv is an array, never a string a shell reads.** `arguments[0]` is the program.
- **The program is found on the child's `PATH`, not ours.**
  - A name without `/` is searched for in the `PATH` of the environment the child is given.
    With none, that is `/usr/bin:/bin`, as execvp's default.
  - **Only the `PATH`'s absolute entries are searched**. An empty entry (`::`, or
    a leading or trailing `:`) and a relative one (`bin`, `.`, `./node_modules/.bin`) would name
    the child's directory - often a folder the person opened, where a program planted under the
    name would run with their rights - so each is passed over. A name found nowhere says how many
    were: "No such file or directory; 2 empty or relative PATH entries were not searched".
    Windows' search passes over the same entries, and never tries the current directory first.
  - A relative path to the program is the child's directory's: exec reads it after the chdir.
    That is the app's own choice, handed over as a path.
  - This is not `posix_spawnp`, which searches the parent's `PATH` (Zed found the same and
    resolves for itself).
- **`find_program(allocator, program, &system_error)`**: the absolute path a program resolves to
  for this process - a name on our own `PATH`'s absolute entries (with `PATHEXT` on Windows), a
  path made absolute against our working directory - allocated, its length + 1 to free. For an app
  that starts one program in many directories and means the one it found once: pyco's git library
  holds git's this way, so a repository's own `git` is never run (`docs/git.md`). Null and said
  when none can be started, with the entries passed over counted.
- **The environment** is either:
  - the app's own with `"NAME=value"` entries over it, where an entry without `=` removes the
    name; or
  - with `replace_environment`, those entries alone. **On Windows, SYSTEMROOT as well**, from the
    app's, unless an entry names it (with a value or without, a removal): without it Winsock,
    CryptoAPI and some DLL loads fail, so a process cannot run at all - Go's `os/exec` does the
    same. Nothing else is added: `TEMP`, `USERPROFILE` and `PATH` are the app's to pass.
  - **One name, one entry.** The entries are applied in order, as `setenv` and `unsetenv` would be:
    a later entry for a name replaces an earlier one, and a removal after a value removes it. Names
    compare as the platform compares them - exactly on macOS and Linux, without case on Windows -
    so the program is searched for on the very `PATH` the child sees.
  - **The child's `PATH`: its absolute entries alone**, inherited or given, in
    their order, and `PATH` removed when none is left - never empty, which is the working directory.
    An empty or relative entry names the child's directory, often a folder the person opened, and a
    program the child starts by name - git's filter, a shell's command - would be found there.
    Absolute is `/` first on macOS and Linux; on Windows a drive with a separator (`C:\x`) or two
    separators (`\\server\share`) - a rooted `\tools` is the current drive's, so it is passed over
    too, in the search as well. **`path_as_given`** hands `PATH` on as it is, for a terminal's
    shell: the person's own. The program itself is searched for on the absolute entries either way:
    with it the relative entries reach the child, and the parent's own search still never tries them.
    No spawn of the library sets it, and `terminal` does not imply it: a terminal's spawn asks for it.
- **`directory`**: the child's working directory; 0 is the app's.
- **The three streams**: `stream_mode_t::null` (`/dev/null`, the default), `inherit` (ours),
  `pipe` (to the app, below), or, for error alone, `merged`: wherever output goes, the shell's
  `2>&1`, one ordered stream (a null or inherited output too). `merged` as input or output is
  refused (`EINVAL`).
- **What it is started with** (`posix_spawn`):
  - **its own process group**, the child its leader, so its pid is its group's id;
  - **every descriptor of ours closed in it** (`POSIX_SPAWN_CLOEXEC_DEFAULT`) but the three it
    is given;
  - **every signal at its default** and none blocked. An ignored signal survives exec, and a
    child that never dies of `SIGPIPE` writes into a closed pipe for ever.
- **What cannot be started** returns an invalid handle and sets `error()`. `system_error` holds
  errno's name for it:
  - `ENOENT`: found nowhere;
  - `EACCES`: found and not to be run, execvp's answer;
  - `ENOEXEC`: a file that is no program;
  - `EINVAL`: no program, or a null argument;
  - `EAGAIN`: the context holds `maximum_processes` already.

## Pipes

```cpp
// the one-shot loop: a run is done when both piped streams are at their end and the child has exited
while (!process::at_end(context, child, process::stream_t::output) || !process::at_end(context, child, process::stream_t::error))
{
    process::wait_output(context, child, 1.0);
    uint32_t got = 0;
    while ((got = process::read(context, child, process::stream_t::output, buffer, sizeof(buffer))) > 0) { ... }
    while ((got = process::read(context, child, process::stream_t::error, buffer, sizeof(buffer))) > 0) { ... }
}
process::wait(context, child, 1.0, &result);
```

- **The thread reads what the child prints** into chunks of a read's size (`PIPE_CHUNK_BYTES`,
  64 KiB, or the bound when smaller), from the context's allocator. **Memory follows what
  waits**: a chunk is made as bytes come and freed as they are taken. A child that prints nothing
  holds nothing, and a `git rev-parse` holds its 41 bytes.
- **The bound** (`spawn_description_t::output_bytes`, 0 for `OUTPUT_BUFFER_BYTES`, 1 MiB) is the
  most that waits on one stream. **At it, the reading stops**: the pipe's reading is switched off
  (`EV_DISABLE`), so the child blocks in its write and nothing more is held, however much it has
  to say. **It comes back at a low watermark**: once a chunk's worth is free, never at any byte
  taken, or a pipe at its bound read 4 KiB at a time is a disable and an enable each time. (That
  is a matter of system calls, not of bytes, so no test asks it.)
- **`read(context, process, stream, bytes, capacity)`** takes what has come, from any thread,
  and never blocks. `readable` says how much waits.
- **`at_end(context, process, stream)`**: every writer of the pipe is gone and nothing waits. The
  writers are the child and any descendant it gave the stream to, so a grandchild that holds the
  output keeps it open after the child's exit. A stream that is no pipe is at its end.
- **`wait_output(context, process, seconds)`** returns when a piped stream has bytes waiting, or
  every piped stream is at its end, or the seconds pass. **Never at the child's exit, which is
  `wait`'s**: an exit with a grandchild holding the pipe, or one stream ended and the other
  silent, would answer at once each time and the loop above spin. With no piped stream it
  answers at once. It blocks: never on a jobs worker.
- **`wait` never drains.** A caller that waits for the exit of a child filling a pipe it does
  not read waits for ever: the child is blocked in its write at the bound and never exits. Read
  while you wait, as the loop above does.
- **What the app writes** (`write(context, process, bytes)`) is copied and written by the thread
  as the child takes it, so a write never blocks. `writing` says how much is not yet taken. Past
  `input_bytes` (0 for `INPUT_QUEUE_BYTES`, 64 MiB) a write is refused whole, nothing
  half-queued. `close_input` closes the child's input **once what was written is taken**, so a
  child reading to its input's end sees all of it.
- **A child that lets go of its input** is not a signal: a write the pipe refuses is `EPIPE` on
  that one descriptor (`F_SETNOSIGPIPE`), never the process-wide `SIG_IGN` a library has no right
  to. The queue is dropped, and later writes are false.
- **The wake**: the thread calls `application::wake()` once for each batch of events that
  brought bytes, an end, or an exit, so a loop at rest turns and its frame takes them. With no
  application the wake is nothing, and a reader waits with `wait_output` or asks each turn.
- **Every pipe is made close-on-exec at both ends**, and every descriptor of ours sits at 3 or
  above: with the app's standard streams closed a pipe would take 0, 1 or 2, a child's end there
  becomes a dup2 onto its own number - which leaves close-on-exec set on macOS, so the child would
  start with that stream closed - and an end of ours there would be overwritten in a child. Our end
  is non-blocking; the child's stays blocking, as a program expects of its stdio. Our copies of the child's ends are closed as soon
  as the spawn is made (or no end ever comes), and a spawn that fails leaks no descriptor. A
  descriptor's number is read and changed only under the context's lock, and closing one and
  marking it closed are one critical section: an event the thread already took out of the queue
  names a number the kernel may since have given to another pipe, and is matched against the
  slot's own open descriptors.

## Ending

- **`exit_t { code, signal, timed_out, stalled }`**:
  - `code` is what it exited with, when no signal ended it;
  - `signal` is the signal that did, 0 for none;
  - `timed_out` says the spawn's `timeout` ended it;
  - `stalled` says its stall limit did (below);
  - a `code` of -1 means the child died before it was watched and another `waitpid` took it (or
    the app set `SIGCHLD` to be ignored, which reaps by itself), so how it ended is lost. Every
    other exit is read from the event itself (`NOTE_EXITSTATUS`).
- **`exited(context, process, &result)`** asks and never blocks.
- **`wait(context, process, seconds, &result)`** blocks until the child ends or the seconds pass.
- **`timeout`** (seconds, 0 for none): past it, **the group is killed at once** (`SIGKILL`). It
  is a deadline, not a request; `stop` is the request. It ends with the child's exit: what the
  child left in its group is not killed when the deadline passes, but at `release`.
- **`set_stall_limit(context, process, seconds)`**: past `seconds` of silence on every piped
  output, **the group is killed** as a timeout kills it, and `exit_t::stalled` says so. For a
  long-lived child asked things one at a time - git's `cat-file`, a language server - where one
  long life is no fault and only a question left unanswered is.
  - The clock starts at the call and again at every byte read from its output or its error: the
    thread turns after every batch of bytes it reads, and starts it there.
  - **It stands still while a stream waits at its `output_bytes`**: the child is blocked in its write
    because the app has not read, which is the app's doing and no stall. When `read` turns the reading
    back on, the clock starts again from then.
  - Armed and cleared at run time as the app's asking goes: armed while something is asked of the
    child, 0 once nothing is. A call for a child that has exited does nothing.
  - Kept in the platform-free core, beside the timeout: each platform's thread already turns after its
    reads and judges the deadlines there, so Linux and Windows have it unchanged.
- **The child's zombie is held until release.** Its exit is recorded when the thread hears it,
  and the child is reaped only at `release`, at `destroy`, or at once when the app released it
  already. While its pid is taken no new process can be given it, so the id of the group it leads
  stays its group's: a signal to that group after the child's exit reaches what it left running,
  and never a stranger's group that took the id once ours emptied. A finished child the app
  holds is a zombie until it is released.
- **`release(context, process)`** lets go, and **ends the whole group**: whatever of it still
  runs is killed, the child's exit or not, and the child is reaped. The handle is nothing at
  once. "The app let go" means everything it started; a process meant to outlive the app leaves
  the group (`setsid`), as a daemon does.
- **Nothing is left behind**: no zombie, since every child is reaped by `release` or `destroy`,
  and no child or descendant in its group, since `destroy` kills every group, after its child's
  exit too, before it returns.

## Stopping

```cpp
process::stop(context, child);                               // terminate now, kill in STOP_GRACE_SECONDS
process::signal(context, child, process::signal_t::interrupt); // a ctrl-c
```

- **Its group, never one pid.** Every signal goes to the group the child leads: the child and
  every descendant that stayed in it. A child that left its own group (`setsid`) is signalled by
  its pid as well.
- **`signal_t`**: `terminate` (SIGTERM), `interrupt` (SIGINT), `hang_up` (SIGHUP), `kill`
  (SIGKILL). Names, not numbers: a Windows half maps them to a Job Object, a console event and a
  pseudo-terminal's close.
- **`signal(context, process, kind)`** is true when a living member of the group took it, the
  child's exit or not. It is false for a handle not held, when nothing of the group lives, and
  when another `waitpid` took the child's exit (below).
- **`stop(context, process, grace)`** terminates the group now and kills whatever of it still
  lives once `grace` seconds pass (0 for `STOP_GRACE_SECONDS`, 5, VS Code's
  `MaximumShutdownTime`). The grace is the group's, not the child's: a child that obeys and a
  grandchild that ignores the terminate are ended, the grandchild at the grace's end.
  - Its end is a time of its own beside the timeout's, so a stop never puts off the timeout's
    deadline, and the thread is woken to sleep until the sooner one.
  - A second stop never lengthens the grace; a shorter one shortens it.
  - The exit is heard as any other: `exit_t::signal` says SIGTERM, or SIGKILL past the grace, or
    `code` says how a child that caught the terminate exited.
  - **A terminal's child is hung up first, not terminated** (below).
- **No call says the group is gone.** No event tells when a group empties, so such a call could
  only be polled; the grace's kill is the guarantee.
- **The group's id is signalled only while it is provably ours.** Before any signal after the
  child's exit, `waitid(... WNOWAIT)` asks that its zombie is still the app's. When another
  `waitpid` took it, nothing is signalled and the log says why: while our stragglers live the id
  cannot be given out, but once they are gone a stranger's group may take it, and the two cannot
  be told apart.

## The terminal

```cpp
process::process_t shell = process::spawn(context, {.arguments = zsh, .argument_count = 2, .environment = term, .environment_count = 1,
                                                    .terminal = true, .terminal_size = {columns, rows, width, height}});
process::write(context, shell, string("ls\n"));                 // typed
uint32_t got = process::read(context, shell, process::stream_t::output, bytes, capacity); // what it shows
process::resize(context, shell, {columns, rows, width, height});
```

- **`spawn_description_t::terminal`**: the child runs on a pseudo-terminal, its controlling
  terminal, which is all three of its streams. Leave `input`, `output` and `error` null (EINVAL
  otherwise). It leads its own session and its own group, and its group is the one in front.
  `terminal_size_t {columns, rows, width, height}` is the window, in cells and pixels (0 for
  unknown pixels; 0 columns or rows for `TERMINAL_COLUMNS` by `TERMINAL_ROWS`, 80 by 24).
- **What it shows** is read from `stream_t::output`, with the chunks, the bound and the
  backpressure of a pipe; `error` is no pipe, at its end at once. **What the app writes is
  typed**: it goes through the terminal's line discipline, which echoes it, edits a line before
  the program reads it, and turns the interrupt character (`^C`) into SIGINT for the group in
  front. The terminal's modes are the kernel's defaults, with `IUTF8` so an erase takes a whole
  UTF-8 character.
- **`close_input` is refused**: a terminal's input ends with its end-of-file character (`^D` at
  a line's start), written by the app. Closing the master ends the terminal, not the input.
- **`resize(context, process, size)`** sets the window; the kernel tells the program in front
  (SIGWINCH).
- **An interrupt is written, not signalled.** `^C` written reaches the job in front, whatever
  group a shell put it in; that is the line discipline's rule, with no pid to race. `signal`'s
  `interrupt` still goes to the child's own group, which an interactive shell ignores. The master
  cannot say which group is in front on macOS (`tcgetpgrp` on it answers 0).
- **`stop` hangs a terminal's child up**, SIGHUP to its group, before the grace's kill. An
  interactive shell ignores SIGTERM and, on SIGHUP, passes it to its jobs, which are in groups of
  their own that only it can reach. Closing the master hangs up nothing on macOS unless the
  leader is reading the terminal, so the hang-up is sent, as alacritty and node-pty send it.
- **`release`** closes the master and kills the group at once. The kernel then hangs up the job
  in front, its controlling process gone.
- **`TERM` and the like** are the environment's, the app's: a terminal emulator sets them.
- **How it is started.** `posix_spawn` cannot give a child a controlling terminal, so a fork
  does it, and the fork child calls only system calls: it clears close-on-exec on its copy of the
  slave, calls `setsid` and `ioctl(TIOCSCTTY)`, then `posix_spawn` with `POSIX_SPAWN_SETEXEC`,
  macOS's exec in place. The attributes and actions are built before the fork, so the terminal's
  child keeps every guarantee of a spawn: `CLOEXEC_DEFAULT` (only 0, 1 and 2 open), every signal
  at its default, none blocked. A fork and `execve` would lose the first, as macOS has no
  `closefrom`. Every signal is blocked on the spawning thread around the fork, so no handler of
  the app's runs in the fork child. An exec failure comes back through a close-on-exec pipe, and
  the fork child is reaped then. xnu's `posix_spawn` fills a struct on the stack and makes the
  system call, with no allocation and no lock. **The one part of this path not read in source**
  is the `posix_spawn_with_filter` hook it calls instead when one is set.
- **The master is close-on-exec from the start** (`posix_openpt` with `O_CLOEXEC`), so a
  terminal has no window, as a pipe has. The input is written through a descriptor of its own
  (`F_DUPFD_CLOEXEC`), so no number is closed twice; a write after the terminal is gone is EIO,
  the input gone.

## Limits, said

- **A descendant that leaves the group** (`setsid`, `setpgid`) is out of reach. macOS has nothing
  that holds it, as a Windows Job Object would. The child itself is always reached (its pid as
  well as its group).
- **A foreign reap leaves a group we will not signal.** An app's `waitpid(-1)`, or `SIGCHLD` set
  to be ignored, takes the child's zombie; after its exit, its group is then never signalled,
  `release` and `destroy` included.
- **A member we may not signal reads as gone.** `kill(-group, 0)` answers EPERM both for a group
  of the child's zombie alone and for one whose living members are another user's (a setuid
  program): either way nothing of it is ours to end.
- **Close-on-exec has a window.** Every descriptor pyco base makes for a child is close-on-exec,
  because other spawners in a process (SDL's, an app's own) do not use `CLOEXEC_DEFAULT`. macOS
  has no `pipe2`, so between `pipe` and `fcntl` a fork elsewhere can take a copy. That window
  cannot be closed from a library; it is named here. libuv has the same on macOS
  (`unix/pipe.c:515-523`, libuv `33395d14`).
- **`SIGPIPE` never kills the app**: `F_SETNOSIGPIPE` on every input pipe, never a process-wide
  `SIG_IGN`.
- **A terminal's background job outlives a release.** A job a shell put in a group of its own and
  that never touches the terminal is reached only through the shell, by `stop`'s hang-up; a
  `release` kills the shell's group at once.
- **A terminal may write `"\r\r\n"` for a newline.** The kernel's `ONLCR` puts `\r` before each
  `\n`, and when its output queue fills between the two it writes the `\r` again (three times in a
  megabyte, through Python's `pty` as well). A terminal draws it the same.
- **Forking a large process costs its page tables.** A terminal's spawn forks the app, and a
  larger app's fork takes longer.

## The platforms

The module is a directory (`pyco_base/src/process/`): `process.cpp` is the core every platform
shares - the records, the chunks, the deadlines, the exit held, every call above - and each
platform supplies a small seam: its queue and thread, a spawn, a signal to a group, a reap, a
stream closed or watched again, a resize. `apple.cpp` is built and run; `linux.cpp` and
`windows.cpp` are **written and not run**: a macOS build compiles
neither (no Linux or Windows headers), as `filesystem.cpp`'s halves are not compiled either.

**What they hold that needs no kernel is tested here** (`rules.cpp`, the case `process_rules`), so
an unrun half rots only where it calls the system: Windows' command line, quoted as
`CommandLineToArgvW` reads it back; its environment, merged and sorted without case, as
`CreateProcessW` takes it; its program search on the child's `PATH` alone with `PATHEXT`; the refusal
of a batch file (CVE-2024-27980), whatever dots, spaces or stream name end its name; the signal
tables; a named pipe's name; its floor and its error codes as errno names them; the word a
thread's events carry on Linux and on Windows; the milliseconds a thread sleeps until a deadline; and Linux's floor,
read from `uname`, the word each of its epoll registrations carries, its timer's value and its
reading of `/proc`.

**Linux** (`linux.cpp`; kernel 5.4 and glibc 2.34, refused below in words - at `create` and
at compile time): one epoll set per context, a pidfd per child - its exit read by
`waitid(P_PIDFD, ..., WNOWAIT)`, so the zombie is held as on macOS, and the same call is the guard
against another `waitpid` - an eventfd for the poke and one timerfd armed for the earliest deadline.
A pidfd is proven to name our child by that call before it is used, since one opened after another
`waitpid` reaped the child names whatever took the number; and **a child whose exit cannot be heard
is held as on macOS**, not a failed spawn, since the program ran: killed through the guarded signal,
its exit read from its zombie by its pid, the zombie kept for release.
`posix_spawn` with `SETPGROUP`, every signal at its default and none blocked, and
`posix_spawn_file_actions_addclosefrom_np(3)` last, glibc's form of `CLOEXEC_DEFAULT`; pipes by
`pipe2(O_CLOEXEC)`, so with no window. `SIGPIPE` is blocked on the I/O thread alone and taken back
by `sigtimedwait` after an `EPIPE`. **A terminal's child needs no fork**: `POSIX_SPAWN_SETSID`
makes it a session's leader before the file actions run, and opening the slave by name without
`O_NOCTTY` makes it the controlling terminal; the master's end is `EIO`. A pipe is in the epoll set
only while its reading or writing is on, since epoll reports a hang-up whatever was asked. **Where
Linux answers differently**: it signals a zombie without a word, so a group of the child's zombie
alone answers `kill(-pgid)` with success; after the child's exit `signal` asks `/proc` whether a
member lives, so it answers as on macOS.

**Windows** (`windows.cpp`; Windows 10 1809, build 17763, refused below in words at
`create` - ConPTY's functions are looked up, so the library still loads there): one I/O completion
port per context. A child is started by `CreateProcessW` in a Job Object of its own from its first
instruction (`PROC_THREAD_ATTRIBUTE_JOB_LIST`), killed when its last handle closes, with no
breakaway and no error dialog for a crash: **nothing escapes on Windows**, where a POSIX descendant
leaves its group with `setsid`. It inherits only the handles it is given
(`PROC_THREAD_ATTRIBUTE_HANDLE_LIST`). Its pipes are named pipes whose server end is ours,
overlapped on the port, and whose client end is the child's, synchronous. **What the kernel may
read or write belongs to the operation until its completion**: a read lands in its own buffer and
is copied into the chunks, a write is copied out of the queue, and a close cancels what is in flight
and leaves its record to its completion; destroy drains the port. No read is issued at the bound.
The exit is the process handle's, waited for on the system's pool and posted to the port; the
handle is the hold a zombie is elsewhere, so no guard is needed. A terminal's child is attached to a
pseudoconsole (ConPTY), with no inherited handle and its three standard handles NULL, and the
pseudoconsole is closed on a thread of its own - before Windows 11 24H2 the close waits for its
output to drain, and the context's thread is its reader, which goes on reading so the program's last
words are kept. At the bound no read is issued, so that close can wait until the app reads, or until
release closes our end; destroy closes our ends first and waits for every close. **The signals**: `kill` ends the job;
`interrupt` is 0x03 typed into a terminal, or CTRL_BREAK to a pipe child that shares our console;
`terminate` closes a terminal's pseudoconsole, or asks a pipe child's windows to close (WM_CLOSE)
with CTRL_BREAK; `hang_up` closes a pseudoconsole. A child pyco base killed reports `signal` 9 (its
code is 1, as libuv's); MSVC's `signal.h` has no SIGKILL. **A windowless console child of a GUI
app has no polite end**: an app with no console starts it with a hidden console of its own
(`CREATE_NO_WINDOW`, or a window would open), which no CTRL_BREAK of ours reaches, and it has no
window to close - `terminate` answers false, and `stop`'s grace ends it.

## Tests

`process_rules` asks the rules above. The cases (`process_exit`, `process_timeout`, `process_stall`, `process_path`,
`process_environment`, `process_release`, `process_contexts`, `process_inheritance`, `process_pipes`,
`process_backpressure`, `process_hazards`, `process_stop`, `process_signals`, `process_terminal`,
and a section of the loop's wait cases for the wake) run `pyco-process-child`, a test-owned program
(`tests/process/child.cpp`), and `/bin/sh` scripts they write themselves. Everything happens in
the suite's own scratch directory, with an environment given whole, never the person's and never
the network. **After every case, `waitpid(-1, WNOHANG)` answers `ECHILD`**: the test process has
no child left, reaped or not. A released child is shown gone (`kill(pid, 0)` answers `ESRCH`; a
zombie would still answer). A grandchild a case starts writes its pid; the case sees it gone the same
way, or kills it itself when it is out of reach by design.
