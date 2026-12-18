// apple.cpp - the process module's macOS half: the seam (internal.h) on a kqueue. The
// thread sleeps until the earliest deadline or an event: each child's exit (EVFILT_PROC, its status
// in the event), each pipe with bytes to read or room to write (EVFILT_READ, EVFILT_WRITE), a poke
// (EVFILT_USER). A child is started by posix_spawn as its own group's leader, or - a terminal's -
// by a fork that makes its session and then posix_spawn in place.

#include "internal.h"

#if defined(__APPLE__)
#include <Availability.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace pyco
{
    namespace process
    {
        static void _filter(process_context_t *state, int32_t descriptor, int16_t filter, uint16_t flags, handle_t handle)
        {
            struct kevent change = {};
            EV_SET(&change, descriptor, filter, flags, 0, 0, (void *)(uintptr_t)handle.value);
            kevent(state->queue.kqueue, &change, 1, nullptr, 0, nullptr);
        }

        // **The child's pid is still ours** - running, or its zombie held - and with it the id of its
        // group, which no new process can be given while the pid is taken. false when another waitpid
        // took the exit (the app's waitpid(-1), or SIGCHLD set to be ignored): once the group empties a
        // stranger's may take the id, and the two cannot be told apart.
        static bool _still_ours(const _process_slot_t &slot)
        {
            siginfo_t info = {};
            return waitid(P_PID, (id_t)slot.pid, &info, WEXITED | WNOHANG | WNOWAIT) == 0 && (!slot.exited || info.si_pid == slot.pid);
        }

        // waitpid for one child, through interruptions.
        static void _reap_pid(int32_t pid)
        {
            int status = 0;
            pid_t reaped = 0;
            do
            {
                reaped = waitpid(pid, &status, 0);
            } while (reaped == -1 && errno == EINTR);
        }

        // **To the group the child leads**, and to the child itself when it has left that group
        // (setsid), the group it made being out of reach - never to an id no longer provably ours.
        // true when a living member took it: a group of the child's zombie alone answers EPERM, not
        // ESRCH. Under the lock.
        bool _signal(process_context_t *state, _process_slot_t *slot, signal_t kind)
        {
            int number = _posix_signal_number(kind);
            if (!_still_ours(*slot))
            {
                log_error("process(%s): the exit of pid %d was taken by another waitpid: its group is not signalled", state->name, slot->pid);
                return false;
            }
            bool reached = kill(-slot->pid, number) == 0;
            if (!slot->exited && getpgid(slot->pid) != slot->pid)
            {
                reached = kill(slot->pid, number) == 0 || reached;
            }
            return reached;
        }

        // The child's zombie reaped, once nobody will signal its group again. Only a zombie still
        // ours: a pid another waitpid took may since be another child's.
        void _reap(process_context_t *state, _process_slot_t *slot)
        {
            PYCO_UNUSED(state); // Windows' reap closes the context's records of it; a zombie needs only its pid
            if (_still_ours(*slot))
            {
                _reap_pid(slot->pid);
            }
        }

        void _io_close(process_context_t *state, _io_t *io)
        {
            PYCO_UNUSED(state); // a closed descriptor leaves the kqueue by itself
            close(io->descriptor);
        }

        void _reading_on(process_context_t *state, handle_t handle, _stream_slot_t *stream) { _filter(state, stream->io.descriptor, EVFILT_READ, EV_ENABLE, handle); }

        void _writing_on(process_context_t *state, handle_t handle, _input_slot_t *input) { _filter(state, input->io.descriptor, EVFILT_WRITE, EV_ENABLE, handle); }

        bool _queue_open(process_context_t *state)
        {
            state->queue.kqueue = kqueue();
            struct kevent user = {};
            EV_SET(&user, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
            bool made = state->queue.kqueue >= 0 && fcntl(state->queue.kqueue, F_SETFD, FD_CLOEXEC) == 0 && kevent(state->queue.kqueue, &user, 1, nullptr, 0, nullptr) == 0;
            if (!made)
            {
                set_error("process::create(%s): %s", state->name, strerror(errno));
                if (state->queue.kqueue >= 0)
                {
                    close(state->queue.kqueue);
                }
            }
            return made;
        }

        void _queue_close(process_context_t *state) { close(state->queue.kqueue); }

        void _queue_poke(process_context_t *state)
        {
            struct kevent user = {};
            EV_SET(&user, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
            kevent(state->queue.kqueue, &user, 1, nullptr, 0, nullptr);
        }

        // The exit, with its status in the event: the zombie is left for release.
        static bool _heard_exit(process_context_t *state, int32_t pid, handle_t handle, int status)
        {
            lock(state->mutex);
            _process_slot_t *slot = _slot(state, handle);
            bool heard = slot && slot->pid == pid && !slot->exited;
            if (heard)
            {
                exit_t ending = _ending_of_status(status);
                _record_exit(state, handle, slot, &ending);
            }
            unlock(state->mutex);
            return heard;
        }

        // **Bytes to read**: into the chunks, until the pipe has no more, its writers are gone, or
        // `bound` bytes wait - and then its reading is switched off, so the child blocks in its
        // write and nothing more is held. Under the lock, the descriptor matched against the slot's own.
        static bool _heard_readable(process_context_t *state, handle_t handle, int32_t descriptor)
        {
            lock(state->mutex);
            _process_slot_t *slot = _slot(state, handle);
            _stream_slot_t *stream = nullptr;
            for (uint32_t index = 0; slot && index < 2 && !stream; index++)
            {
                stream = slot->streams[index].open && slot->streams[index].io.descriptor == descriptor ? &slot->streams[index] : nullptr;
            }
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
                ssize_t got = ::read(descriptor, _chunk_bytes(chunk) + chunk->end, room);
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
                    if (got < 0)
                    {
                        log_error("process(%s): reading a child's pipe failed: %s", state->name, strerror(errno));
                    }
                    _stream_ended(state, stream); // EOF: every writer gone, the child and any descendant that held it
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
                _filter(state, descriptor, EVFILT_READ, EV_DISABLE, handle); // full: the child waits in its write
                stream->reading = false;
            }
            if (changed)
            {
                broadcast(state->changed);
            }
            unlock(state->mutex);
            return changed;
        }

        // **Room to write**: the queue written as far as the pipe takes it. A write the pipe refuses
        // because the child let go of its input is EPIPE - never SIGPIPE, the descriptor set so
        // (F_SETNOSIGPIPE) - or EIO from a terminal whose slave is gone, and the input is gone. An
        // empty queue switches the watching off, or closes the input when close_input asked for it.
        static bool _heard_writable(process_context_t *state, handle_t handle, int32_t descriptor)
        {
            lock(state->mutex);
            _process_slot_t *slot = _slot(state, handle);
            _input_slot_t *input = slot && slot->input.open && slot->input.io.descriptor == descriptor ? &slot->input : nullptr;
            bool changed = false;
            for (_chunk_t *first = input ? _input_front(input) : nullptr; first; first = _input_front(input))
            {
                ssize_t wrote = ::write(descriptor, _chunk_bytes(first) + first->begin, first->end - first->begin);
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
                _input_refused(state, input);
                changed = true;
            }
            if (input && _input_drained(state, input))
            {
                _filter(state, descriptor, EVFILT_WRITE, EV_DISABLE, handle);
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
            struct kevent events[16];
            for (;;)
            {
                lock(state->mutex);
                float64_t earliest = _deadlines_passed(state, now());
                unlock(state->mutex);
                int64_t milliseconds = _wait_milliseconds(earliest, now(), _WAIT_LIMIT_MILLISECONDS);
                struct timespec timeout = {(time_t)(milliseconds / 1000), (long)(milliseconds % 1000) * 1000000};
                int count = kevent(state->queue.kqueue, nullptr, 0, events, (int)PYCO_COUNT_OF(events), milliseconds < 0 ? nullptr : &timeout);
                if (count < 0 && errno != EINTR)
                {
                    log_error("process(%s): kevent failed: %s", state->name, strerror(errno));
                    thread_sleep(10); // what failed is the system's: asked again, not spun on
                }
                bool changed = false;
                for (int index = 0; index < count; index++)
                {
                    const struct kevent &event = events[index];
                    handle_t handle = {(uint64_t)(uintptr_t)event.udata};
                    if (event.filter == EVFILT_PROC && (event.fflags & NOTE_EXIT))
                    {
                        changed = _heard_exit(state, (int32_t)event.ident, handle, (int)event.data) || changed; // NOTE_EXITSTATUS: waitpid's status
                    }
                    else if (event.filter == EVFILT_READ)
                    {
                        changed = _heard_readable(state, handle, (int32_t)event.ident) || changed;
                    }
                    else if (event.filter == EVFILT_WRITE)
                    {
                        changed = _heard_writable(state, handle, (int32_t)event.ident) || changed;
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

        static int _chdir_action(posix_spawn_file_actions_t *actions, const char *directory)
        {
#if __MAC_OS_X_VERSION_MIN_REQUIRED >= 260000
            return posix_spawn_file_actions_addchdir(actions, directory);
#else
            return posix_spawn_file_actions_addchdir_np(actions, directory);
#endif
        }

        // The child's three streams: /dev/null, ours, its end of a pipe, or - error alone - wherever
        // output went (2>&1, after output's action). With POSIX_SPAWN_CLOEXEC_DEFAULT every descriptor
        // without an action is closed in the child - the three as well, so an inherited one is said,
        // or the child starts with it closed and its first open() takes its number. One an action
        // opens or dup2's is the child's already ("only file descriptors explicitly manipulated via
        // file_actions are made available", posix_spawn_file_actions_addclose(3)).
        static int _stream_action(posix_spawn_file_actions_t *actions, int descriptor, stream_mode_t mode, int child_end)
        {
            switch (mode)
            {
            case stream_mode_t::null:
                return posix_spawn_file_actions_addopen(actions, descriptor, "/dev/null", descriptor == STDIN_FILENO ? O_RDONLY : O_WRONLY, 0);
            case stream_mode_t::inherit:
                return posix_spawn_file_actions_addinherit_np(actions, descriptor);
            case stream_mode_t::pipe:
                return posix_spawn_file_actions_adddup2(actions, child_end, descriptor);
            case stream_mode_t::merged:
                return posix_spawn_file_actions_adddup2(actions, STDOUT_FILENO, descriptor);
            }
            return EINVAL;
        }

        // **A pipe, both ends close-on-exec**: another spawner in the app (SDL's, the app's own) that
        // does not use CLOEXEC_DEFAULT must not carry our end into its child - Zed's git hung on a
        // read() so, its stdin's write end held by an unrelated child. macOS has no pipe2: between
        // pipe() and fcntl() a fork elsewhere can take a copy, a window a library cannot close (libuv's
        // pipe.c:515-523 has it too). Both ends lifted to 3 or above. Our end is non-blocking; the
        // child's stays blocking, as a program expects of its stdio.
        static int _make_pipe(int ends[2], int ours)
        {
            if (pipe(ends) != 0)
            {
                ends[0] = ends[1] = -1;
                return errno;
            }
            int error = _lift(&ends[0]);
            error = error ? error : _lift(&ends[1]);
            bool made = !error && fcntl(ends[0], F_SETFD, FD_CLOEXEC) == 0 && fcntl(ends[1], F_SETFD, FD_CLOEXEC) == 0 &&
                        fcntl(ends[ours], F_SETFL, fcntl(ends[ours], F_GETFL) | O_NONBLOCK) == 0;
            // A write to a child that let go of its input is EPIPE and not SIGPIPE, for this one
            // descriptor - never the process-wide SIG_IGN a library has no right to.
            made = made && (ours == 0 || fcntl(ends[1], F_SETNOSIGPIPE, 1) == 0);
            if (!made)
            {
                error = error ? error : errno;
                for (int end = 0; end < 2; end++)
                {
                    if (ends[end] >= 0)
                    {
                        close(ends[end]);
                    }
                }
                ends[0] = ends[1] = -1;
                return error;
            }
            return 0;
        }

        // **A pseudo-terminal**: the master ours; the slave the child's, opened close-on-exec here and
        // given IUTF8 and the window's size before the child has it.
        static int _make_terminal(const terminal_size_t &size, int *master, int *slave)
        {
            char name[128];
            int32_t error = _open_master(master, name, sizeof(name));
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

        // **A terminal's child**: posix_spawn cannot make a controlling terminal, so a fork, whose
        // child calls only system calls - fcntl, setsid, ioctl(TIOCSCTTY), posix_spawn, write, _exit -
        // and then posix_spawn with POSIX_SPAWN_SETEXEC, macOS's exec in place: the attributes and
        // actions built before the fork keep every guarantee a spawn has (CLOEXEC_DEFAULT, every
        // signal at its default, none blocked), which a fork and execve would lose - macOS has no
        // closefrom. xnu's posix_spawn fills a struct on the stack and makes the system call, with no
        // allocation or lock; the posix_spawn_with_filter hook it calls instead when one is set is
        // the one part of this path not read in source. With SETEXEC a dup2 from a close-on-exec
        // descriptor fails (EBADF), so the child clears that on its own copy of the slave.
        //
        // **Every signal is blocked on this thread around the fork**, as libuv blocks them, so no
        // handler of the app's runs in the fork child before the exec resets them. No case drives
        // that race deterministically, and it is no second copy of a rule held elsewhere.
        //
        // An exec failure comes back through `report`, close-on-exec: nothing read is a program
        // running; an errno read is the fork child's, which is reaped here.
        static int _spawn_in_terminal(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions, const posix_spawnattr_t *attributes, char *const arguments[], char *const environment[], int slave, int report[2])
        {
            sigset_t every = {};
            sigset_t previous = {};
            sigfillset(&every);
            pthread_sigmask(SIG_SETMASK, &every, &previous);
            pid_t child = fork();
            if (child == 0)
            {
                int failure = 0;
                if (fcntl(slave, F_SETFD, 0) != 0 || setsid() < 0 || ioctl(slave, TIOCSCTTY, 0) != 0)
                {
                    failure = errno;
                }
                else
                {
                    failure = posix_spawn(nullptr, path, actions, attributes, arguments, environment);
                }
                ::write(report[1], &failure, sizeof(failure)); // all a fork child can say
                _exit(127);
            }
            int forked = child < 0 ? errno : 0;
            pthread_sigmask(SIG_SETMASK, &previous, nullptr);
            if (forked)
            {
                return forked;
            }
            close(report[1]);
            report[1] = -1;
            int failure = 0;
            ssize_t got = 0;
            do
            {
                got = ::read(report[0], &failure, sizeof(failure));
            } while (got == -1 && errno == EINTR);
            if (got > 0)
            {
                _reap_pid(child); // the fork child, exiting 127
                return failure;
            }
            *pid = child;
            return 0;
        }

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

            // The pipes: ends[n] is stream n's, [0] the read end and [1] the write end. Ours is the
            // write end of the input and the read end of the other two; the child's is dup2'd onto
            // its stream, and our copy of it closed once the spawn is made, or no end ever comes. A
            // terminal takes the same places: the master as the output's end and, through a
            // descriptor of its own, the input's - so no number is ever closed twice - and the slave
            // as the child's, dup2'd onto all three; `report` carries an exec failure back.
            const stream_mode_t modes[3] = {description.input, description.output, description.error};
            int ends[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}};
            int report[2] = {-1, -1};
            if (description.terminal && !error)
            {
                error = _make_terminal(description.terminal_size, &ends[1][0], &ends[1][1]);
                if (!error)
                {
                    ends[0][1] = fcntl(ends[1][0], F_DUPFD_CLOEXEC, STDERR_FILENO + 1); // above the three, as _lift's
                    error = ends[0][1] < 0 ? errno : 0;
                }
                if (!error && pipe(report) != 0)
                {
                    error = errno;
                }
                for (int end = 0; end < 2 && !error; end++)
                {
                    error = _lift(&report[end]);
                    if (!error && fcntl(report[end], F_SETFD, FD_CLOEXEC) != 0)
                    {
                        error = errno; // close-on-exec after pipe(): the window named above
                    }
                }
            }
            for (int descriptor = 0; descriptor < 3 && !error; descriptor++)
            {
                if (modes[descriptor] == stream_mode_t::pipe)
                {
                    error = _make_pipe(ends[descriptor], descriptor == STDIN_FILENO ? 1 : 0);
                }
            }
            posix_spawn_file_actions_t actions = nullptr;
            posix_spawnattr_t attributes = nullptr;
            bool actions_made = false;
            bool attributes_made = false;
            if (!error)
            {
                error = posix_spawn_file_actions_init(&actions);
                actions_made = !error;
            }
            if (!error && description.directory)
            {
                error = _chdir_action(&actions, description.directory);
            }
            for (int descriptor = 0; descriptor < 3 && !error; descriptor++)
            {
                error = description.terminal ? posix_spawn_file_actions_adddup2(&actions, ends[1][1], descriptor) : _stream_action(&actions, descriptor, modes[descriptor], ends[descriptor][descriptor == STDIN_FILENO ? 0 : 1]);
            }
            if (!error)
            {
                error = posix_spawnattr_init(&attributes);
                attributes_made = !error;
            }
            if (!error)
            {
                // Every signal at its default - an ignored one survives exec, and a child that
                // never dies of SIGPIPE writes into a closed pipe for ever - and none blocked.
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
                    // A terminal's child has made its own session before the exec in place - its
                    // group's leader too, its pid the group's id - so it takes no SETPGROUP.
                    short placement = description.terminal ? POSIX_SPAWN_SETEXEC : POSIX_SPAWN_SETPGROUP;
                    error = posix_spawnattr_setflags(&attributes, (short)(placement | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_CLOEXEC_DEFAULT));
                }
            }

            if (!error)
            {
                lock(state->mutex);
                pid_t pid = 0;
                error = description.terminal ? _spawn_in_terminal(&pid, resolved, &actions, &attributes, arguments, environment.entries, ends[1][1], report)
                                             : posix_spawn(&pid, resolved, &actions, &attributes, arguments, environment.entries);
                if (!error)
                {
                    slot->pid = (int32_t)pid;
                    slot->terminal = description.terminal;
                    // Our ends become the slot's, each watched: an output's reading on from the
                    // start, the input's writing off until something is queued.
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
                        _filter(state, ours, EVFILT_READ, EV_ADD, handle);
                    }
                    if (ends[0][1] >= 0)
                    {
                        slot->input.io.descriptor = ends[0][1];
                        slot->input.piped = slot->input.open = true;
                        _filter(state, ends[0][1], EVFILT_WRITE, EV_ADD | EV_DISABLE, handle);
                        ends[0][1] = -1;
                    }
                    // The exit is heard by the thread, its status in the event. A child that has
                    // died already cannot be watched (ESRCH): its exit is read here, from its zombie
                    // - left, as the thread leaves it, for release.
                    struct kevent watch = {};
                    EV_SET(&watch, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT | NOTE_EXITSTATUS, 0, (void *)(uintptr_t)handle.value);
                    if (kevent(state->queue.kqueue, &watch, 1, nullptr, 0, nullptr) != 0)
                    {
                        if (errno != ESRCH)
                        {
                            log_error("process::spawn(%s): its exit cannot be watched (%s): killed", program, strerror(errno));
                            _signal(state, slot, signal_t::kill);
                        }
                        siginfo_t info = {};
                        int read = 0;
                        do
                        {
                            read = waitid(P_PID, (id_t)slot->pid, &info, WEXITED | WNOWAIT);
                        } while (read == -1 && errno == EINTR);
                        exit_t ending = _ending_of_info(info);
                        _record_exit(state, handle, slot, read == 0 ? &ending : nullptr);
                    }
                }
                unlock(state->mutex);
            }
            // Every end left here: the child's copies, which are its own now, and ours when the spawn
            // failed. A failure leaks no descriptor.
            for (int descriptor = 0; descriptor < 3; descriptor++)
            {
                for (int end = 0; end < 2; end++)
                {
                    if (ends[descriptor][end] >= 0)
                    {
                        close(ends[descriptor][end]);
                    }
                }
            }
            for (int end = 0; end < 2; end++)
            {
                if (report[end] >= 0)
                {
                    close(report[end]);
                }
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
