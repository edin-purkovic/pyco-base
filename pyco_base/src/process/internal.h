#pragma once
// pyco_base/src/process/internal.h - what the files under pyco_base/src/process/ share.
// process.cpp is the module's platform-free core: the registry, the slots, the chunks a child's
// output waits in and its input is queued in, the exit's record, the zombie's and the stop's
// rules, the deadlines, and every public call. A platform supplies the seam below: its queue and
// its I/O thread, a spawn, a signal to a group, a reap, a stream closed or watched again, a
// resize. apple.cpp is the half built and run (kqueue); linux.cpp (epoll, pidfd) and windows.cpp
// (CreateProcessW, a Job Object, an IOCP) are written and not run. posix.cpp is
// what macOS and Linux share. rules.cpp is every rule of a platform's that needs no kernel - the
// Windows command line, its environment block and its search, the signal tables, the deadline a
// thread sleeps until - compiled on every platform and tested on the one the cases run on, so an
// unrun half rots only where it calls the system.
//
// **A descriptor's number is read and changed only under the lock**, and closing one and marking it
// closed are one critical section: an event the thread took out of the queue before a close names
// a number the kernel may since have given to another pipe, and is matched against the slot's own
// open descriptors - never acted on by its number alone.

#include "../internal.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#if !defined(_WIN32)
#include <signal.h>
#endif

namespace pyco
{
    namespace process
    {
        // A run of bytes: what reads from a pipe brought, or one write the app queued, held until it
        // is taken. Its bytes follow it in the same block. **Memory follows what waits**: a chunk is
        // made as bytes come and freed as they are taken, so a child that prints nothing holds none.
        struct _chunk_t
        {
            _chunk_t *next;
            uint32_t begin, end; // [begin, end): still to be taken
            uint32_t capacity;
        };

        struct _chunks_t
        {
            _chunk_t *first, *last;
            uint32_t held; // bytes in them
        };

        // The platform's end of a stream: a descriptor, or on Windows a handle and the read or write
        // it has in flight.
#if defined(_WIN32)
        struct _io_t
        {
            void *handle;
            void *pending; // the read or write in flight, its record windows.cpp's: forgotten at a close, freed at its completion
        };
#else
        struct _io_t
        {
            int32_t descriptor;
        };
#endif

        // An output or error stream, from our side: its read end.
        struct _stream_slot_t
        {
            _io_t io;   // while `open`
            bool piped; // spawned with a pipe or a terminal: what at_end and read ask about
            bool open;
            bool ended;   // its writers are gone (the end), or reading it failed
            bool reading; // its reading is on: off while `bound` bytes wait
            uint32_t bound;
            _chunks_t waiting;
            uint64_t landed; // every byte ever read into it: the stall limit's clock restarts when this moves
            // **A chunk's room refused** on the thread: the stream closed there - so the child meets a
            // closed pipe, never one nobody reads - and `ended` set, which is no end of its writers':
            // `process::refused` says so.
            bool refused;
        };

        // The input, from our side: its write end.
        struct _input_slot_t
        {
            _io_t io; // while `open`
            bool piped;
            bool open;
            bool closing;  // close_input asked: closed once the queue is written
            bool gone;     // the child let go of it: a write was refused
            bool watching; // its writing is on: while something is queued
            uint32_t bound;
            _chunks_t queued;
        };

        // What a platform holds of a child beside its pid.
#if defined(__linux__)
        struct _child_t
        {
            int32_t pidfd; // its exit heard on it, its zombie read and reaped through it; -1 when none was opened
            bool lost;     // its pid was found not ours at the spawn: never asked about, signalled or reaped by number
        };
#elif defined(_WIN32)
        struct _child_t
        {
            void *process, *job, *wait; // the process handle - the hold a zombie is elsewhere - its Job Object, its exit's wait
            void *console;              // a terminal's pseudoconsole, until it is closed
            void *port;                 // the context's, and `key` the exit's word: what the wait's callback posts, set before it is registered
            uint64_t key;
            bool killed; // our TerminateJobObject ended it while it ran: its code 1 is signal 9
            // (&slot->child is the wait's callback's context: a pool's items never move, and _reap
            // unregisters the wait before the slot is released.)
            bool shares_console; // created on our console: CTRL_BREAK reaches it
        };
#else
        struct _child_t
        {
        };
#endif

        struct _process_slot_t
        {
            int32_t pid; // its group's id too, on POSIX: the child leads its own group
            _child_t child;
            exit_t ending;             // how it ended, once `exited`
            bool exited;               // heard, and `ending` written; on POSIX its zombie held until release
            bool released;             // the app let go while it ran: the thread reaps it and frees the slot at its exit
            bool terminal;             // its streams are a pseudo-terminal: the output stream's end is the master
            float64_t timeout_end;     // now()'s time the spawn's timeout kills its group; 0 for none
            float64_t grace_end;       // now()'s time stop's grace kills what lives of its group; 0 for none
            float64_t stall_limit;     // set_stall_limit's seconds; 0 for none
            float64_t stall_end;       // now()'s time its silence kills its group; 0 while none is armed or a stream waits at its bound
            uint64_t stall_landed;     // the streams' `landed` when the clock last started
            _stream_slot_t streams[2]; // stream_t::output, stream_t::error
            _input_slot_t input;
        };

        // A platform's queue: what its I/O thread sleeps in and is woken through.
#if defined(__linux__)
        struct _queue_t
        {
            int32_t epoll, poke, timer; // epoll, an eventfd, one timerfd armed for the earliest deadline
        };
#elif defined(_WIN32)
        struct _queue_t
        {
            void *port;       // the IOCP
            uint32_t pending; // operations in flight: destroy drains the port until none is
            int32_t pipes;    // pipes made, for each one's name: counted with InterlockedIncrement
        };
#else
        struct _queue_t
        {
            int32_t kqueue;
        };
#endif

        struct process_context_t
        {
            context_t self;
            uint32_t context_id;
            allocator_t *allocator;
            char name[32];
            mutex_t mutex;       // everything below, and every slot
            condition_t changed; // broadcast at every exit, bytes read, end reached: what wait() and wait_output() sleep on
            pool_t<_process_slot_t> processes;
            uint32_t running; // children whose exit is still to be heard
            bool stopping;    // destroy has begun: the thread ends once `running` is 0
            _queue_t queue;
            thread_t thread;
        };

        // ---- the core's, for a platform's thread and spawn (process.cpp) ----

        _process_slot_t *_slot(process_context_t *state, handle_t handle); // a slot, released or not; under the lock
        char *_chunk_bytes(_chunk_t *chunk);
        uint32_t _chunk_size(const _stream_slot_t &stream);
        // The tail chunk's room for the next read, a chunk made when it has none; `room` the bytes
        // the read may bring, never past the bound. Under the lock.
        _chunk_t *_chunk_room(process_context_t *state, _stream_slot_t *stream, uint32_t *room); // null where its room was refused: `_stream_refused` then
        void _stream_refused(process_context_t *state, _stream_slot_t *stream);                  // ended as refused, never as its writers' end
        void _chunk_landed(_stream_slot_t *stream, _chunk_t *chunk, uint32_t count);             // `count` bytes came into it
        void _chunk_drop_empty(process_context_t *state, _stream_slot_t *stream);                // a tail chunk a read made and nothing filled
        void _stream_ended(process_context_t *state, _stream_slot_t *stream);                    // its writers gone: ended and closed
        _chunk_t *_input_front(_input_slot_t *input);                                            // what is to be written next, 0 for nothing
        void _input_took(process_context_t *state, _input_slot_t *input, uint32_t count);
        void _input_refused(process_context_t *state, _input_slot_t *input); // the child let go: the queue dropped, the input gone
        // The queue written out: the input closed when close_input asked for it; true when the
        // input is still open and its writing is to be switched off.
        bool _input_drained(process_context_t *state, _input_slot_t *input);
        // How it ended - or nothing known (`ending` 0), when another waitpid took it first. Its hold
        // is kept for release; one already released is reaped and its slot freed. Under the lock.
        void _record_exit(process_context_t *state, handle_t handle, _process_slot_t *slot, const exit_t *ending);
        // Every deadline passed by now: a timeout kills its group, a grace kills what lives of it, a
        // stall limit's silence kills it - its clock first started again where bytes landed since, and
        // held while a stream waits at its bound. -> the earliest still to come, 0 for none. Under
        // the lock. The thread calls it after every batch of events, so bytes landed restart the
        // clock as they come.
        float64_t _deadlines_passed(process_context_t *state, float64_t moment);
        bool _thread_done(process_context_t *state); // destroy has begun and no exit is still to be heard

        // ---- the seam: each platform's (apple.cpp, linux.cpp, windows.cpp) ----

        bool _queue_open(process_context_t *state); // false + errno's meaning in error()
        void _queue_close(process_context_t *state);
        void _queue_poke(process_context_t *state); // the thread looks again: destroy began, or a deadline came sooner
        int32_t _thread_main(void *user_data);
        // A child started into `slot` (pid, child, streams, terminal) and watched; its streams'
        // bounds already set and the slot reserved. Called without the lock, which the platform
        // takes around the start and the watch. -> 0, or the reason as errno names it; the child's
        // PATH entries passed over by the search, empty or relative, in `*skipped`.
        int32_t _spawn(process_context_t *state, handle_t handle, _process_slot_t *slot, const spawn_description_t &description, uint32_t *skipped);
        // **A program's absolute path, for `find_program`**: a name on the app's own PATH, its absolute
        // entries alone (the others counted in `*skipped`), with PATHEXT on Windows; a path made absolute
        // against the app's working directory, and asked whether it can be run. -> 0, or errno's reason
        // (ENOENT, EACCES, ENAMETOOLONG, ENOMEM where a room of `allocator` was refused, EINVAL for a
        // Windows batch file).
        int32_t _find_program(allocator_t *allocator, const char *program, char *resolved, size_t capacity, uint32_t *skipped);
        // To its group, never one pid; never to an id no longer provably its group's. true when a
        // living member took it. Under the lock.
        bool _signal(process_context_t *state, _process_slot_t *slot, signal_t kind);
        void _reap(process_context_t *state, _process_slot_t *slot); // what holds the exited child let go: at release, at destroy, at a released child's exit
        void _io_close(process_context_t *state, _io_t *io);         // closed and unwatched, under the lock
        void _reading_on(process_context_t *state, handle_t handle, _stream_slot_t *stream);
        void _writing_on(process_context_t *state, handle_t handle, _input_slot_t *input);
        bool _resize(_process_slot_t *slot, const terminal_size_t &size);

#if !defined(_WIN32)
        // ---- what macOS and Linux share (posix.cpp) ----

        // The environment a child is given, as pointers into the app's `environ` and the
        // description's strings: nothing is copied. With overrides, an entry of the app's whose
        // name an override names is left out, and an override without `=` is a removal alone.
        struct _environment_t
        {
            char **entries; // zero-terminated
            uint32_t count, capacity;
            const char *search_path; // the PATH as merged, before its entries are kept to the absolute: the search's
            char *path;              // "PATH=" and its absolute entries, allocated; null when none
            size_t path_bytes;
        };
        bool _environment_build(allocator_t *allocator, const spawn_description_t &description, _environment_t *environment); // the app's environ merged; false where its room was refused
        // `own` merged with the description's entries: one name, one entry (posix.cpp says how).
        bool _environment_merge(allocator_t *allocator, const char *const *own, uint32_t own_count, const spawn_description_t &description, _environment_t *environment);
        void _environment_free(allocator_t *allocator, _environment_t *environment);
        const char *_environment_path(const _environment_t &environment); // the PATH searched: as merged, or execvp's default
        // The program on the child's PATH's absolute entries, a relative path from the child's directory
        // (posix.cpp says how); the empty and relative entries passed over counted in `*skipped`. -> 0,
        // ENOENT or EACCES, as execvp answers.
        int32_t _resolve(const char *program, const char *path, const char *directory, char *resolved, size_t capacity, uint32_t *skipped);
        exit_t _ending_of_status(int status);          // waitpid's status
        exit_t _ending_of_info(const siginfo_t &info); // waitid's
        // A descriptor of ours moved to 3 or above, close-on-exec (posix.cpp says why). -> 0, or
        // errno's reason with it closed and -1.
        int32_t _lift(int32_t *descriptor);
        // A terminal's master, close-on-exec, non-blocking and lifted, and the slave's name. -> 0 or errno.
        int32_t _open_master(int32_t *master, char *name, size_t capacity);
        // A terminal's modes: the kernel's, with IUTF8 - erase takes a whole UTF-8 character - and
        // the window's size. -> 0 or errno.
        int32_t _terminal_modes(int32_t descriptor, const terminal_size_t &size);
#endif

        // ---- the rules of every platform that need no kernel (rules.cpp), compiled everywhere ----

        // The milliseconds a thread sleeps from `moment` until `earliest` (0: none - for ever, -1),
        // rounded up so it never wakes before the deadline and spins; at most `limit`.
        int64_t _wait_milliseconds(float64_t earliest, float64_t moment, int64_t limit);
        constexpr int64_t _WAIT_LIMIT_MILLISECONDS = 3600000; // a far deadline is slept toward an hour at a time
        int32_t _posix_signal_number(signal_t kind);          // SIGTERM, SIGINT, SIGHUP, SIGKILL, by their numbers on every POSIX

        // How a Windows half carries out a signal_t.
        enum class _windows_action_t : uint32_t
        {
            none = 0,            // nothing reaches it: signal answers false, and why
            terminate_job,       // TerminateJobObject: the whole job
            interrupt_typed,     // 0x03 written into the pseudoconsole's input, which ConPTY makes CTRL_C_EVENT
            control_break,       // GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, its group): only a child sharing our console
            close_console,       // ClosePseudoConsole: CTRL_CLOSE_EVENT to every client, the console's polite end
            close_windows_break, // WM_CLOSE to its top-level windows, and CTRL_BREAK when it shares our console
        };
        _windows_action_t _windows_action(signal_t kind, bool terminal);
        // Windows' exit_t for an exit code: 9 in `signal` when pyco ended the job (TerminateJobObject
        // with code 1, as libuv), else the code - a crash is a code (0xC0000005 and the like).
        exit_t _windows_ending(uint32_t code, bool killed_by_us);

        // **One argument as Microsoft's rules read it back** (CommandLineToArgvW, and the C runtime's
        // parse): quoted when it is empty or holds a space, a tab, a newline, a vertical tab or a
        // quote; inside quotes a quote is escaped, and the backslashes before a quote - or before the
        // closing one - are doubled. Microsoft's parse splits only on a space and a tab; the newline
        // and the vertical tab are quoted for a program that splits its line with isspace, as the
        // canonical ArgvQuote does ("Everyone quotes command line arguments the wrong way").
        // Appended to `line`; -> false when it does not fit.
        bool _windows_quote(const char *argument, char *line, size_t capacity, size_t *length);
        // The whole command line, arguments joined by one space. -> false when it does not fit.
        bool _windows_command_line(const char *const *arguments, uint32_t count, char *line, size_t capacity);
        // **A batch file is refused** (CVE-2024-27980, node's answer): cmd.exe parses its arguments a
        // second time and no quoting is safe. Its extension compared without case, after the dots and
        // spaces Windows strips from a name's end ("run.bat." and "run.bat " are batch files).
        bool _windows_is_batch(const char *path);
        // The environment a child is given, merged: the app's own entries with the description's over
        // them - names compared without case, as Windows does - or the description's alone, and
        // then SYSTEMROOT, the one exception (rules.cpp says why). One name, one entry: the
        // description's applied in order, a later entry for a name replacing an earlier one.
        // `entries` the result, room for own_count + environment_count + 1, `count` set. Nothing is
        // copied.
        void _windows_environment_merge(const char *const *own, uint32_t own_count, const spawn_description_t &description, const char **entries, uint32_t *count);
        // The block CreateProcessW takes with CREATE_UNICODE_ENVIRONMENT: UTF-16, each "NAME=value" ended by a 0,
        // sorted by name without case (A-Z folded; the rest by code unit), ended by one more 0. -> its code units,
        // allocated; `length` in code units. Null where a room was refused, nothing kept.
        uint16_t *_windows_environment_block(allocator_t *allocator, const char *const *entries, uint32_t count, uint32_t *length);
        void _windows_environment_block_free(allocator_t *allocator, uint16_t *block, uint32_t length);
        // **The program, found as the child will look for it**: a path (it has a / or \ or a drive)
        // taken from the child's directory when it is relative; a name searched for on the child's
        // PATH alone (`;`-separated, an entry's quotes taken off), its absolute entries alone - never
        // the app's own directory or the current one, which Windows' own search tries first, and
        // never the child's through an empty or relative entry, each counted in
        // `*skipped`: a program planted there would be found. Each candidate as it is when its
        // name has an extension, then with each PATHEXT extension (`;`-separated, ".COM;.EXE" when
        // the child has none). `exists` asks the system. -> 0, ENOENT, or EINVAL for a batch file.
        int32_t _windows_search(const char *program, const char *path, const char *path_extensions, const char *directory, bool (*exists)(const char *path, void *user_data), void *user_data, char *resolved, size_t capacity,
                                uint32_t *skipped);
        // **A Windows path absolute on its own**: a drive with a separator (`C:\x`), or two separators
        // (`\\server\share`, `\\?\C:\x`). A rooted path (`\x`, `/x`) is the current drive's, and a drive with none
        // (`C:x`) that drive's current directory - each the child's working directory's - so neither is one.
        bool _windows_fully_qualified(const char *path, size_t length);
        // **A PATH entry kept to its absolute entries**: `entry` a "NAME=value" environment entry, its
        // name kept as written; the value's entries split by ':' (by ';' with `windows`, an entry's quotes taken off
        // for the test and kept in the text), each kept when absolute - '/' first, or fully qualified on Windows - in
        // their order. `*made` the new entry, allocated (`*bytes` to free), or null when none is left: the name is
        // then removed, never empty. -> false where its room was refused, nothing made.
        bool _path_absolute_only(allocator_t *allocator, const char *entry, bool windows, char **made, size_t *bytes);
        // A named pipe's name, ours alone: \\.\pipe\pyco-<pid>-<context>-<counter>.
        bool _windows_pipe_name(uint32_t process_id, uint32_t context_id, uint32_t counter, char *name, size_t capacity);
        // An entry's value by its name, without case, in a merged environment; nullptr for none.
        const char *_windows_environment_find(const char *const *entries, uint32_t count, const char *name);
        // Windows' floor (10 1809, build 17763, for ConPTY), read from
        // RtlGetVersion's major, minor and build.
        bool _windows_version_at_least(uint32_t major, uint32_t minor, uint32_t build, uint32_t floor_major, uint32_t floor_minor, uint32_t floor_build);
        // A Windows error code as errno names it, for spawn's answer; EIO for one it has no name for.
        int32_t _windows_errno(uint32_t code);
        // Linux's floor (5.4, for pidfd_open and waitid's P_PIDFD), read from
        // uname's release ("5.15.0-91-generic").
        bool _linux_release_at_least(const char *release, uint32_t major, uint32_t minor);
        // What woke a thread on Linux and on Windows: each registration in the epoll set, and each
        // completion posted to a port, carries one 64-bit word, the child's handle with its type's
        // bits - always handle_type_t::process - holding the kind instead, so an event of a slot
        // since freed or reused fails the generation's check. Windows posts the poke and the exit.
        enum class _watch_t : uint32_t
        {
            poke = 0, // the eventfd
            deadline, // the timerfd
            exit,     // a child's pidfd
            output,
            error,
            input,
        };
        uint64_t _watch_data(handle_t handle, _watch_t kind);
        _watch_t _watch_of(uint64_t data, handle_t *handle); // the handle invalid for the poke and the deadline
        // The timerfd's value for the earliest deadline: 0 disarms a timerfd, so 0 is none and a
        // deadline due already is armed at one nanosecond; rounded and bounded as _wait_milliseconds.
        int64_t _linux_timer_nanoseconds(float64_t earliest, float64_t moment);
        // One /proc/<pid>/stat line: a living member of `group`, its state neither a zombie's (Z)
        // nor a dead one's (X, x). The command's name is in parentheses and may hold them: the
        // fields are read after the last ')'.
        bool _linux_stat_member(const char *line, int32_t group);
    } // namespace process
} // namespace pyco
