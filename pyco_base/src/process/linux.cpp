// linux.cpp - the process module's Linux half: the seam (internal.h) on epoll,
// written and not run - the machine this is developed on has no Linux headers. The thread sleeps
// in epoll_wait until an event: each child's exit (its pidfd readable), each pipe with bytes to
// read or room to write, a poke (an eventfd), the earliest deadline (one timerfd, armed each pass).
// A child is started by posix_spawn as its own group's leader, or - a terminal's - as its own
// session's, the slave opened by the spawn so that it becomes the controlling terminal.
//
// **The floors**: kernel 5.4 - pidfd_open (5.3) and waitid's P_PIDFD
// (5.4) - refused at create with words; glibc 2.34 - posix_spawn_file_actions_addclosefrom_np -
// refused at compile time.
//
// **epoll's registrations follow the watching**: a pipe's end is in the epoll set only while its
// reading or writing is on, and taken out when it goes off, because epoll reports EPOLLHUP and
// EPOLLERR whatever the events asked for - a full pipe whose writer left, or an input whose reader
// left, would wake the thread for ever. A descriptor is taken out before it is closed: the set
// holds the open file, not the number, and a copy of it elsewhere keeps it there.

#include "internal.h"

#if defined(__linux__)
#if !defined(__GLIBC__) || __GLIBC__ < 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ < 34)
#error "pyco base's process module needs glibc 2.34 or newer (posix_spawn_file_actions_addclosefrom_np)"
#endif
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

namespace pyco
{
    namespace process
    {
        // waitid's P_PIDFD, the kernel's 3 (include/uapi/linux/wait.h): glibc's idtype_t has no name
        // for it at the floor's 2.34. pidfd_open and pidfd_send_signal by their system calls, for
        // the same reason.
        constexpr int _WAIT_PIDFD = 3;

        static int32_t _pidfd_open(int32_t pid) { return (int32_t)syscall(SYS_pidfd_open, pid, 0); } // close-on-exec always

        static int _pidfd_send_signal(int32_t pidfd, int number) { return (int)syscall(SYS_pidfd_send_signal, pidfd, number, nullptr, 0); }

        // waitid for the child, through interruptions: by its pidfd, or - when it has none, its
        // pidfd never opened - by its pid, which is safe while its zombie, ours, holds the number.
        static int _wait_child(const _process_slot_t &slot, siginfo_t *info, int options)
        {
            int asked = 0;
            do
            {
                asked = slot.child.pidfd >= 0 ? waitid((idtype_t)_WAIT_PIDFD, (id_t)slot.child.pidfd, info, options) : waitid(P_PID, (id_t)slot.pid, info, options);
            } while (asked == -1 && errno == EINTR);
            return asked;
        }

        // A descriptor put in the set. -> 0, or errno's reason, read before the log can change it.
        static int32_t _watch(process_context_t *state, int operation, int32_t descriptor, uint32_t events, uint64_t data)
        {
            struct epoll_event event = {};
            event.events = events;
            event.data.u64 = data;
            int32_t error = epoll_ctl(state->queue.epoll, operation, descriptor, &event) == 0 ? 0 : errno;
            if (error)
            {
                log_error("process(%s): epoll_ctl failed: %s", state->name, strerror(error));
            }
            return error;
        }

        static void _unwatch(process_context_t *state, int32_t descriptor)
        {
            epoll_ctl(state->queue.epoll, EPOLL_CTL_DEL, descriptor, nullptr); // ENOENT when it was not in: nothing to do
        }

        // **The child's pid is still ours** - running, or its zombie held - and with it the id of its
        // group: only a child of ours that is not reaped is waitable. false when another waitpid took
        // the exit (ECHILD), as on macOS - and for a pidfd opened after such a reap, which names
        // whatever took the number since.
        static bool _still_ours(const _process_slot_t &slot)
        {
            siginfo_t info = {};
            return !slot.child.lost && _wait_child(slot, &info, WEXITED | WNOHANG | WNOWAIT) == 0 && (!slot.exited || info.si_pid == slot.pid);
        }

        // **A living member of the group**, read from /proc: Linux signals a zombie without a word,
        // so a group of the child's zombie alone answers kill(-pgid) with success, where macOS
        // answers EPERM. Asked only after the child's exit; before it the child is the member.
        static bool _group_lives(int32_t group)
        {
            DIR *processes = opendir("/proc");
            bool lives = false;
            for (struct dirent *entry = processes ? readdir(processes) : nullptr; entry && !lives; entry = readdir(processes))
            {
                if (entry->d_name[0] < '1' || entry->d_name[0] > '9')
                {
                    continue;
                }
                char path[64];
                snprintf(path, sizeof(path), "/proc/%s/stat", entry->d_name);
                int descriptor = open(path, O_RDONLY | O_CLOEXEC);
                if (descriptor < 0)
                {
                    continue; // gone since the listing
                }
                char line[512];
                ssize_t got = ::read(descriptor, line, sizeof(line) - 1);
                close(descriptor);
                line[got > 0 ? got : 0] = 0;
                lives = _linux_stat_member(line, group);
            }
            if (processes)
            {
                closedir(processes);
            }
            return lives;
        }

        // **To the group the child leads**, and to the child itself through its pidfd when it has
        // left that group (setsid) - never to an id no longer provably ours. true when a living
        // member took it. Under the lock.
        bool _signal(process_context_t *state, _process_slot_t *slot, signal_t kind)
        {
            int number = _posix_signal_number(kind);
            if (!_still_ours(*slot))
            {
                log_error("process(%s): the exit of pid %d was taken by another waitpid: its group is not signalled", state->name, slot->pid);
                return false;
            }
            bool lives = !slot->exited || _group_lives(slot->pid); // asked before the signal, which may end them
            bool reached = kill(-slot->pid, number) == 0 && lives;
            if (!slot->exited && getpgid(slot->pid) != slot->pid)
            {
                int sent = slot->child.pidfd >= 0 ? _pidfd_send_signal(slot->child.pidfd, number) : kill(slot->pid, number); // proven ours above
                reached = sent == 0 || reached;
            }
            return reached;
        }

        // The child's zombie reaped, once nobody will signal its group again, and its pidfd closed -
        // out of the epoll set since its exit was heard, or never in it.
        void _reap(process_context_t *state, _process_slot_t *slot)
        {
            PYCO_UNUSED(state);
            if (_still_ours(*slot))
            {
                siginfo_t info = {};
                _wait_child(*slot, &info, WEXITED);
            }
            if (slot->child.pidfd >= 0)
            {
                close(slot->child.pidfd);
            }
            slot->child.pidfd = -1;
        }

        void _io_close(process_context_t *state, _io_t *io)
        {
            _unwatch(state, io->descriptor);
            close(io->descriptor);
        }

        void _reading_on(process_context_t *state, handle_t handle, _stream_slot_t *stream)
        {
            _process_slot_t *slot = _slot(state, handle);
            _watch_t kind = slot && stream == &slot->streams[(uint32_t)stream_t::error] ? _watch_t::error : _watch_t::output;
            _watch(state, EPOLL_CTL_ADD, stream->io.descriptor, EPOLLIN, _watch_data(handle, kind));
        }

        void _writing_on(process_context_t *state, handle_t handle, _input_slot_t *input) { _watch(state, EPOLL_CTL_ADD, input->io.descriptor, EPOLLOUT, _watch_data(handle, _watch_t::input)); }

        bool _queue_open(process_context_t *state)
        {
            state->queue = {-1, -1, -1};
            struct utsname system = {};
            if (uname(&system) != 0 || !_linux_release_at_least(system.release, 5, 4))
            {
                set_error("process::create(%s): Linux %s is older than 5.4, which the process module needs (pidfd_open, waitid's P_PIDFD)", state->name, system.release);
                return false;
            }
            state->queue.epoll = epoll_create1(EPOLL_CLOEXEC);
            state->queue.poke = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
            state->queue.timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
            int32_t error = state->queue.epoll < 0 || state->queue.poke < 0 || state->queue.timer < 0 ? errno : 0;
            if (!error)
            {
                error = _watch(state, EPOLL_CTL_ADD, state->queue.poke, EPOLLIN, _watch_data({}, _watch_t::poke));
            }
            if (!error)
            {
                error = _watch(state, EPOLL_CTL_ADD, state->queue.timer, EPOLLIN, _watch_data({}, _watch_t::deadline));
            }
            if (error)
            {
                set_error("process::create(%s): %s", state->name, strerror(error));
                _queue_close(state);
            }
            return !error;
        }

        void _queue_close(process_context_t *state)
        {
            const int32_t descriptors[3] = {state->queue.epoll, state->queue.poke, state->queue.timer};
            for (uint32_t index = 0; index < 3; index++)
            {
                if (descriptors[index] >= 0)
                {
                    close(descriptors[index]);
                }
            }
            state->queue = {-1, -1, -1};
        }

        // The eventfd's count raised: it stays readable until the thread drains it, so a poke made
        // before the thread sleeps is not lost.
        void _queue_poke(process_context_t *state)
        {
            uint64_t one = 1;
            ssize_t wrote = ::write(state->queue.poke, &one, sizeof(one));
            PYCO_UNUSED(wrote); // EAGAIN only at a count near 2^64: the thread is woken already
        }

        static void _drain(int32_t descriptor)
        {
            uint64_t count = 0;
            ssize_t got = ::read(descriptor, &count, sizeof(count));
            PYCO_UNUSED(got); // EAGAIN: drained already
        }

        // The timer armed for the earliest deadline, or disarmed when there is none.
        static void _arm(process_context_t *state, float64_t earliest)
        {
            int64_t nanoseconds = _linux_timer_nanoseconds(earliest, now());
            struct itimerspec value = {};
            value.it_value.tv_sec = (time_t)(nanoseconds / 1000000000);
            value.it_value.tv_nsec = (long)(nanoseconds % 1000000000);
            if (timerfd_settime(state->queue.timer, 0, &value, nullptr) != 0)
            {
                log_error("process(%s): timerfd_settime failed: %s", state->name, strerror(errno));
            }
        }

        // The exit, read from the zombie through the pidfd and left for release. Its pidfd taken out
        // of the set: readable from now on, it would be heard for ever.
        static bool _heard_exit(process_context_t *state, handle_t handle)
        {
            lock(state->mutex);
            _process_slot_t *slot = _slot(state, handle);
            bool heard = false;
            if (slot && slot->pid && !slot->exited)
            {
                siginfo_t info = {};
                int asked = _wait_child(*slot, &info, WEXITED | WNOHANG | WNOWAIT);
                if (asked != 0 || info.si_pid == slot->pid) // ECHILD: another waitpid took it, nothing known
                {
                    _unwatch(state, slot->child.pidfd);
                    exit_t ending = _ending_of_info(info);
                    _record_exit(state, handle, slot, asked == 0 ? &ending : nullptr);
                    heard = true;
                }
            }
            unlock(state->mutex);
            return heard;
        }

        // **Bytes to read**: into the chunks, until the pipe has no more, its writers are gone, or
        // `bound` bytes wait - and then it is taken out of the set, so the child blocks in its write
        // and nothing more is held. A terminal's master answers EIO once the slave's last holder is
        // gone: its end, as EOF is a pipe's. Under the lock.
        static bool _heard_readable(process_context_t *state, handle_t handle, stream_t which)
        {
            lock(state->mutex);
            _process_slot_t *slot = _slot(state, handle);
            _stream_slot_t *stream = slot && slot->streams[(uint32_t)which].open ? &slot->streams[(uint32_t)which] : nullptr;
            bool changed = false;
            while (stream && stream->open && stream->waiting.held < stream->bound)
            {
                uint32_t room = 0;
                _chunk_t *chunk = _chunk_room(state, stream, &room);
                if (!chunk)
                {
                    _stream_refused(state, stream); // its room refused: closed, never read into nothing
                    changed = true;
                    break;
                }
                ssize_t got = ::read(stream->io.descriptor, _chunk_bytes(chunk) + chunk->end, room);
                if (got > 0)
                {
                    _chunk_landed(stream, chunk, (uint32_t)got);
                    changed = true;
                    continue;
                }
                if (got < 0 && errno == EINTR)
                {
                    continue;
                }
                if (got == 0 || errno != EAGAIN)
                {
                    if (got < 0 && !(errno == EIO && slot->terminal))
                    {
                        log_error("process(%s): reading a child's pipe failed: %s", state->name, strerror(errno));
                    }
                    _stream_ended(state, stream);
                    changed = true;
                }
                break;
            }
            if (stream)
            {
                _chunk_drop_empty(state, stream);
            }
            if (stream && stream->open && stream->reading && stream->waiting.held >= stream->bound)
            {
                _unwatch(state, stream->io.descriptor); // full: the child waits in its write
                stream->reading = false;
            }
            if (changed)
            {
                broadcast(state->changed);
            }
            unlock(state->mutex);
            return changed;
        }

        // **Room to write**: the queue written as far as the pipe takes it. A write to a child that
        // let go of its input is EPIPE, its SIGPIPE blocked on this thread and taken back at once -
        // Linux has no F_SETNOSIGPIPE, and a library has no right to a process-wide SIG_IGN - or EIO
        // from a terminal whose slave is gone, and the input is gone. An empty queue takes it out of
        // the set, or closes it when close_input asked for it.
        static bool _heard_writable(process_context_t *state, handle_t handle)
        {
            lock(state->mutex);
            _process_slot_t *slot = _slot(state, handle);
            _input_slot_t *input = slot && slot->input.open ? &slot->input : nullptr;
            bool changed = false;
            for (_chunk_t *first = input ? _input_front(input) : nullptr; first; first = _input_front(input))
            {
                ssize_t wrote = ::write(input->io.descriptor, _chunk_bytes(first) + first->begin, first->end - first->begin);
                if (wrote > 0)
                {
                    _input_took(state, input, (uint32_t)wrote);
                    changed = true;
                    continue;
                }
                if (wrote < 0 && errno == EINTR)
                {
                    continue;
                }
                if (wrote < 0 && errno == EAGAIN)
                {
                    break;
                }
                if (wrote < 0 && errno == EPIPE)
                {
                    sigset_t pipe_signal = {};
                    sigemptyset(&pipe_signal);
                    sigaddset(&pipe_signal, SIGPIPE);
                    struct timespec none = {};
                    while (sigtimedwait(&pipe_signal, nullptr, &none) == -1 && errno == EINTR)
                    {
                    }
                }
                _input_refused(state, input);
                changed = true;
            }
            if (input && _input_drained(state, input))
            {
                _unwatch(state, input->io.descriptor);
                input->watching = false;
            }
            if (changed)
            {
                broadcast(state->changed);
            }
            unlock(state->mutex);
            return changed;
        }

        int32_t _thread_main(void *user_data)
        {
            process_context_t *state = (process_context_t *)user_data;
            sigset_t pipe_signal = {};
            sigemptyset(&pipe_signal);
            sigaddset(&pipe_signal, SIGPIPE);
            pthread_sigmask(SIG_BLOCK, &pipe_signal, nullptr); // this thread's writes alone: _heard_writable takes it back
            struct epoll_event events[16];
            for (;;)
            {
                lock(state->mutex);
                float64_t earliest = _deadlines_passed(state, now());
                unlock(state->mutex);
                _arm(state, earliest);
                int count = epoll_wait(state->queue.epoll, events, (int)PYCO_COUNT_OF(events), -1);
                if (count < 0 && errno != EINTR)
                {
                    log_error("process(%s): epoll_wait failed: %s", state->name, strerror(errno));
                    thread_sleep(10); // what failed is the system's: asked again, not spun on
                }
                bool changed = false;
                for (int index = 0; index < count; index++)
                {
                    handle_t handle = {};
                    switch (_watch_of(events[index].data.u64, &handle))
                    {
                    case _watch_t::poke:
                        _drain(state->queue.poke);
                        break;
                    case _watch_t::deadline:
                        _drain(state->queue.timer); // the deadlines are read at the top of the loop
                        break;
                    case _watch_t::exit:
                        changed = _heard_exit(state, handle) || changed;
                        break;
                    case _watch_t::output:
                        changed = _heard_readable(state, handle, stream_t::output) || changed;
                        break;
                    case _watch_t::error:
                        changed = _heard_readable(state, handle, stream_t::error) || changed;
                        break;
                    case _watch_t::input:
                        changed = _heard_writable(state, handle) || changed;
                        break;
                    }
                }
                if (changed)
                {
                    application::wake(); // once a batch: a loop at rest turns and the app finds it all; nothing before init
                }
                if (_thread_done(state))
                {
                    return 0;
                }
            }
        }

        // The child's three streams: /dev/null, ours, its end of a pipe, or - error alone - wherever
        // output went (2>&1, after output's action). Every descriptor from 3 up is closed by the
        // last action (addclosefrom_np, glibc's CLOEXEC_DEFAULT), so an inherited one needs none.
        static int _stream_action(posix_spawn_file_actions_t *actions, int descriptor, stream_mode_t mode, int child_end)
        {
            switch (mode)
            {
            case stream_mode_t::null:
                return posix_spawn_file_actions_addopen(actions, descriptor, "/dev/null", descriptor == STDIN_FILENO ? O_RDONLY : O_WRONLY, 0);
            case stream_mode_t::inherit:
                return 0;
            case stream_mode_t::pipe:
                return posix_spawn_file_actions_adddup2(actions, child_end, descriptor);
            case stream_mode_t::merged:
                return posix_spawn_file_actions_adddup2(actions, STDOUT_FILENO, descriptor);
            }
            return EINVAL;
        }

        // **A pipe, both ends close-on-exec from the start** (pipe2: no window, unlike macOS), and
        // lifted to 3 or above (_lift says why). Our end is non-blocking; the child's stays
        // blocking, as a program expects of its stdio.
        static int _make_pipe(int ends[2], int ours)
        {
            if (pipe2(ends, O_CLOEXEC) != 0)
            {
                ends[0] = ends[1] = -1;
                return errno;
            }
            int error = _lift(&ends[0]);
            error = error ? error : _lift(&ends[1]);
            if (!error && fcntl(ends[ours], F_SETFL, fcntl(ends[ours], F_GETFL) | O_NONBLOCK) != 0)
            {
                error = errno;
            }
            if (error)
            {
                for (int end = 0; end < 2; end++)
                {
                    if (ends[end] >= 0)
                    {
                        close(ends[end]);
                    }
                }
                ends[0] = ends[1] = -1;
            }
            return error;
        }

        // **A pseudo-terminal**: the master ours; the slave opened here too, close-on-exec and
        // without becoming our controlling terminal, for its modes and the window's size - and held
        // open until the child has opened its own, so the master never reads the slave's end (EIO)
        // before the child has begun.
        static int _make_terminal(const terminal_size_t &size, int *master, int *slave, char *name, size_t capacity)
        {
            int32_t error = _open_master(master, name, capacity);
            *slave = -1;
            if (!error)
            {
                *slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC);
                error = *slave < 0 ? errno : _lift(slave);
                error = error ? error : _terminal_modes(*slave, size);
            }
            if (error)
            {
                if (*master >= 0)
                {
                    close(*master);
                }
                if (*slave >= 0)
                {
                    close(*slave);
                }
                *master = *slave = -1;
            }
            return error;
        }

        // **The exit heard on the child's pidfd**, once the pidfd is proven to name our child: a pidfd
        // opened after another waitpid reaped it names whatever took the number since, so it is
        // asked as _still_ours asks. **ESRCH from pidfd_open is the pid gone when asked** - reaped by
        // another waitpid - and the number is not asked about by pid either: a child of ours may
        // have taken it since (our next spawn, the app's fork), and waitid(P_PID) would answer for
        // that one. Either way the child is lost to us: the exit nothing known, nothing signalled,
        // never asked about again. EMFILE, ENFILE and ENOMEM come after the kernel found the pid,
        // so for them the pid's own question is the proof, as macOS's guard is. The program did
        // run: a child of ours whose exit cannot be heard - no pidfd, or one the set refused - is
        // killed through the guarded _signal and its exit read from its zombie here, held for
        // release, as macOS does when it cannot watch one. Under the lock.
        static void _hold(process_context_t *state, handle_t handle, _process_slot_t *slot, const char *program, int32_t unopened)
        {
            int32_t unheard = unopened;
            slot->child.lost = unopened == ESRCH;
            bool ours = _still_ours(*slot); // by the pidfd, or with none by the pid; false once lost
            if (slot->child.pidfd >= 0 && !ours)
            {
                close(slot->child.pidfd);
                slot->child.pidfd = -1;
                slot->child.lost = true;
                unheard = ECHILD;
            }
            if (!unheard)
            {
                unheard = _watch(state, EPOLL_CTL_ADD, slot->child.pidfd, EPOLLIN, _watch_data(handle, _watch_t::exit));
            }
            if (!unheard)
            {
                return;
            }
            siginfo_t info = {};
            int read = -1;
            if (ours)
            {
                log_error("process::spawn(%s): its exit cannot be watched (%s): killed", program, strerror(unheard));
                _signal(state, slot, signal_t::kill);
                read = _wait_child(*slot, &info, WEXITED | WNOWAIT);
            }
            exit_t ending = _ending_of_info(info);
            _record_exit(state, handle, slot, read == 0 ? &ending : nullptr);
        }

        // **A terminal's child by posix_spawn alone**, no fork: POSIX_SPAWN_SETSID makes it its own
        // session's leader, and glibc's spawn applies SETSID before the file actions
        // (sysdeps/unix/sysv/linux/spawni.c, __spawni_child); the first action opens the slave by its
        // name onto 0 without O_NOCTTY, and a session leader with no controlling terminal acquires
        // the terminal it opens (drivers/tty/tty_io.c, tty_open -> tty_open_proc_set_tty). Then 1 and
        // 2 are its copies. An exec failure comes back from posix_spawn itself, as glibc's spawn
        // waits for the exec (CLONE_VFORK).
        int32_t _spawn(process_context_t *state, handle_t handle, _process_slot_t *slot, const spawn_description_t &description, uint32_t *skipped)
        {
            allocator_t *allocator = state->allocator;
            const char *program = description.arguments[0];
            char **arguments = allocate_array<char *>(allocator, (size_t)description.argument_count + 1);
            _environment_t environment = {};
            if (!arguments || !_environment_build(allocator, description, &environment))
            {
                // Its rooms refused: nothing started, ENOMEM its errno.
                free(allocator, arguments, sizeof(char *) * ((size_t)description.argument_count + 1));
                _environment_free(allocator, &environment);
                return ENOMEM;
            }
            for (uint32_t index = 0; index < description.argument_count; index++)
            {
                arguments[index] = (char *)description.arguments[index]; // posix_spawn's type: it writes nothing
            }
            arguments[description.argument_count] = nullptr;
            char resolved[PATH_MAX];
            int32_t error = _resolve(program, _environment_path(environment), description.directory, resolved, sizeof(resolved), skipped);

            // The pipes: ends[n] is stream n's, [0] the read end and [1] the write end, as on macOS. A
            // terminal's master is the output's end and, through a descriptor of its own, the
            // input's; `slave` is our copy of the slave, held until the spawn is made.
            const stream_mode_t modes[3] = {description.input, description.output, description.error};
            int ends[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}};
            int slave = -1;
            char slave_name[128] = {};
            if (description.terminal && !error)
            {
                error = _make_terminal(description.terminal_size, &ends[1][0], &slave, slave_name, sizeof(slave_name));
                if (!error)
                {
                    ends[0][1] = fcntl(ends[1][0], F_DUPFD_CLOEXEC, STDERR_FILENO + 1); // above the three, as _lift's
                    error = ends[0][1] < 0 ? errno : 0;
                }
            }
            for (int descriptor = 0; descriptor < 3 && !error && !description.terminal; descriptor++)
            {
                if (modes[descriptor] == stream_mode_t::pipe)
                {
                    error = _make_pipe(ends[descriptor], descriptor == STDIN_FILENO ? 1 : 0);
                }
            }
            posix_spawn_file_actions_t actions = {};
            posix_spawnattr_t attributes = {};
            bool actions_made = false;
            bool attributes_made = false;
            if (!error)
            {
                error = posix_spawn_file_actions_init(&actions);
                actions_made = !error;
            }
            if (!error && description.directory)
            {
                error = posix_spawn_file_actions_addchdir_np(&actions, description.directory);
            }
            if (!error && description.terminal)
            {
                error = posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, slave_name, O_RDWR, 0);
                for (int descriptor = 1; descriptor < 3 && !error; descriptor++)
                {
                    error = posix_spawn_file_actions_adddup2(&actions, STDIN_FILENO, descriptor);
                }
            }
            for (int descriptor = 0; descriptor < 3 && !error && !description.terminal; descriptor++)
            {
                error = _stream_action(&actions, descriptor, modes[descriptor], ends[descriptor][descriptor == STDIN_FILENO ? 0 : 1]);
            }
            if (!error)
            {
                error = posix_spawn_file_actions_addclosefrom_np(&actions, 3); // last: the dup2s above read from above 2
            }
            if (!error)
            {
                error = posix_spawnattr_init(&attributes);
                attributes_made = !error;
            }
            if (!error)
            {
                // Every signal at its default and none blocked, as on macOS.
                sigset_t every = {};
                sigset_t none = {};
                sigfillset(&every);
                sigemptyset(&none);
                error = posix_spawnattr_setsigdefault(&attributes, &every);
                if (!error)
                {
                    error = posix_spawnattr_setsigmask(&attributes, &none);
                }
                if (!error && !description.terminal)
                {
                    error = posix_spawnattr_setpgroup(&attributes, 0); // its own group, its pid the group's id
                }
                if (!error)
                {
                    // A terminal's child leads its own session - its group's leader too, its pid the
                    // group's id - and a session leader cannot be given a group (setpgid: EPERM).
                    short placement = description.terminal ? POSIX_SPAWN_SETSID : POSIX_SPAWN_SETPGROUP;
                    error = posix_spawnattr_setflags(&attributes, (short)(placement | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK));
                }
            }

            if (!error)
            {
                lock(state->mutex);
                // Our ends are in the set before the child exists, so a failure to watch them fails
                // the spawn with no child to undo: an output's reading on from the start. The
                // input's writing waits for something queued.
                for (uint32_t index = 0; index < 2 && !error; index++)
                {
                    int ours = ends[index + 1][0];
                    _watch_t kind = index == (uint32_t)stream_t::output ? _watch_t::output : _watch_t::error;
                    if (ours >= 0)
                    {
                        error = _watch(state, EPOLL_CTL_ADD, ours, EPOLLIN, _watch_data(handle, kind));
                    }
                }
                pid_t pid = 0;
                if (!error)
                {
                    error = posix_spawn(&pid, resolved, &actions, &attributes, arguments, environment.entries);
                }
                if (!error)
                {
                    slot->pid = (int32_t)pid;
                    slot->child.pidfd = _pidfd_open((int32_t)pid);
                    int32_t unopened = slot->child.pidfd < 0 ? errno : 0;
                    slot->terminal = description.terminal;
                    for (uint32_t index = 0; index < 2; index++)
                    {
                        _stream_slot_t *stream = &slot->streams[index];
                        int ours = ends[index + 1][0];
                        if (ours < 0)
                        {
                            continue;
                        }
                        stream->io.descriptor = ours;
                        stream->piped = stream->open = stream->reading = true;
                        ends[index + 1][0] = -1;
                    }
                    if (ends[0][1] >= 0)
                    {
                        slot->input.io.descriptor = ends[0][1];
                        slot->input.piped = slot->input.open = true;
                        ends[0][1] = -1;
                    }
                    _hold(state, handle, slot, program, unopened);
                }
                unlock(state->mutex);
            }
            // Every end left here: the child's copies, which are its own now, and ours when the spawn
            // failed - out of the set first. A failure leaks no descriptor.
            for (int descriptor = 0; descriptor < 3; descriptor++)
            {
                for (int end = 0; end < 2; end++)
                {
                    if (ends[descriptor][end] >= 0)
                    {
                        _unwatch(state, ends[descriptor][end]);
                        close(ends[descriptor][end]);
                    }
                }
            }
            if (slave >= 0)
            {
                close(slave);
            }
            if (attributes_made)
            {
                posix_spawnattr_destroy(&attributes);
            }
            if (actions_made)
            {
                posix_spawn_file_actions_destroy(&actions);
            }
            free(allocator, arguments, sizeof(char *) * ((size_t)description.argument_count + 1));
            _environment_free(allocator, &environment);
            return error;
        }
    } // namespace process
} // namespace pyco
#endif
