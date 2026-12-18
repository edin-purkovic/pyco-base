// tests/process/child.cpp - pyco-process-child: the program the process cases run. Each
// behaviour is one the cases ask for by name, and what it says it says in its exit code or in a
// file the case names - never on our terminal, and never anywhere the case did not choose:
//   pyco-process-child exit N          exits with N
//   pyco-process-child signal N        sends itself signal N
//   pyco-process-child sleep SECONDS   sleeps, then exits with 0
//   pyco-process-child cwd FILE        writes its working directory into FILE
//   pyco-process-child env NAME FILE   writes NAME's value into FILE, or "<unset>"
//   pyco-process-child fds FILE        writes the descriptors open in it, "0,1,2", into FILE - asked
//                                      before FILE is opened, so FILE's own is not among them
//   pyco-process-child echo            copies its input to its output until its input ends
//   pyco-process-child bytes N         writes N bytes to its output, byte i being i % 251
//   pyco-process-child both N          writes "out K\n" to its output and "err K\n" to its error, K from 0 to N - 1, in turn
//   pyco-process-child grandchild FILE SECONDS
//                                      forks a grandchild that writes its descriptors into FILE (as fds does), holds
//                                      the streams it was given for SECONDS and exits; the child exits at once
//   pyco-process-child quiet-err SECONDS
//                                      closes its output and holds its error, silent, for SECONDS
//   pyco-process-child print-after MILLISECONDS TEXT
//                                      writes TEXT to its output after that long
//   pyco-process-child ignore-term FILE SECONDS
//                                      ignores SIGTERM, then writes its pid into FILE and sleeps
//   pyco-process-child tree FILE SECONDS
//                                      forks a grandchild that writes its pid into FILE; both sleep
//   pyco-process-child tree-ignoring FILE SECONDS
//                                      as tree, the grandchild ignoring SIGTERM (before its pid is written)
//   pyco-process-child leave FILE SECONDS
//                                      as tree, the child exiting at once: the grandchild is left in its group
//   pyco-process-child escape FILE SECONDS
//                                      as tree, the grandchild leaving the group first (setsid)
//   pyco-process-child count-term FILE MILLISECONDS
//                                      counts the SIGTERMs sent to it - every one, through kqueue: two sent
//                                      before it runs are one delivery to a handler - ignoring them; writes
//                                      its pid into FILE once counting, lives that long after the first, then
//                                      writes the count into FILE and exits 0
//   pyco-process-child count-hup FILE MILLISECONDS
//                                      as count-term, for SIGHUP
//   pyco-process-child terminal FILE   writes what its terminal is to it into FILE, as one line: its streams
//                                      terminals, the leader of its session and group, its group the one in
//                                      front, /dev/tty its own, IUTF8, the window's size, and its descriptors
//   pyco-process-child winch FILE      writes its pid into FILE once listening, and after the first SIGWINCH the
//                                      window's new size
// A use it does not know exits with 64 (EX_USAGE). Nothing of pyco base's is linked: a child of the
// module under test is not the module.

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static const int USAGE = 64;

static int _write_file(const char *path, const char *text)
{
    FILE *file = fopen(path, "wb");
    if (!file)
    {
        return 2;
    }
    size_t length = strlen(text);
    bool written = fwrite(text, 1, length, file) == length;
    return fclose(file) == 0 && written ? 0 : 2;
}

// Every byte written, through short writes and interruptions; false when the reader is gone.
static bool _write_all(int descriptor, const char *bytes, size_t length)
{
    while (length)
    {
        ssize_t wrote = write(descriptor, bytes, length);
        if (wrote < 0)
        {
            return false;
        }
        bytes += wrote;
        length -= (size_t)wrote;
    }
    return true;
}

// The descriptors open, "0,1,2".
static void _descriptors_text(char *text, size_t capacity)
{
    size_t length = 0;
    text[0] = 0;
    for (int descriptor = 0; descriptor < 1024 && length + 8 < capacity; descriptor++)
    {
        if (fcntl(descriptor, F_GETFD) != -1)
        {
            length += (size_t)snprintf(text + length, capacity - length, "%s%d", length ? "," : "", descriptor);
        }
    }
}

static int _list_descriptors(const char *path)
{
    char open_ones[4096];
    _descriptors_text(open_ones, sizeof(open_ones));
    return _write_file(path, open_ones);
}

// FILE written whole or not at all - beside it, then renamed - so a case polling for it never
// reads half a pid.
static int _write_pid(const char *path)
{
    char beside[PATH_MAX];
    char text[32];
    snprintf(beside, sizeof(beside), "%s.part", path);
    snprintf(text, sizeof(text), "%d", (int)getpid());
    return _write_file(beside, text) == 0 && rename(beside, path) == 0 ? 0 : 2;
}

// A grandchild that writes its pid and sleeps, ignoring SIGTERM or in a session of its own first
// when asked; the child goes on with what its mode says. The child's pid when it is the child.
static pid_t _fork_grandchild(const char *path, unsigned seconds, bool ignore_term, bool escape)
{
    pid_t grandchild = fork();
    if (grandchild == 0)
    {
        if (ignore_term)
        {
            signal(SIGTERM, SIG_IGN);
        }
        if (escape)
        {
            setsid();
        }
        _write_pid(path);
        sleep(seconds);
        _exit(0);
    }
    return grandchild;
}

// A signal heard through kqueue, which records every attempt to deliver it - even to a signal
// ignored, and where a handler sees two sent before it runs as one. The pid is written once
// listening; false when the queue could not be made.
static bool _listen(int number, const char *path, int *queue)
{
    signal(number, SIG_IGN);
    *queue = kqueue();
    struct kevent change = {};
    EV_SET(&change, number, EVFILT_SIGNAL, EV_ADD, 0, 0, nullptr);
    return *queue >= 0 && kevent(*queue, &change, 1, nullptr, 0, nullptr) == 0 && _write_pid(path) == 0;
}

// How many times `number` was sent: the first waited for, then MILLISECONDS more, the count into FILE.
static int _count_signal(int number, const char *path, int milliseconds)
{
    int queue = -1;
    if (!_listen(number, path, &queue))
    {
        return 2;
    }
    long heard = 0;
    struct kevent event = {};
    if (kevent(queue, nullptr, 0, &event, 1, nullptr) == 1)
    {
        heard += (long)event.data;
    }
    struct timespec left = {milliseconds / 1000, (long)(milliseconds % 1000) * 1000000};
    int slept = 0;
    do
    {
        slept = nanosleep(&left, &left);
    } while (slept == -1 && errno == EINTR);
    struct timespec none = {};
    if (kevent(queue, nullptr, 0, &event, 1, &none) == 1)
    {
        heard += (long)event.data; // every later one, counted since the first
    }
    char text[24];
    snprintf(text, sizeof(text), "%ld", heard);
    return _write_file(path, text);
}

int main(int argument_count, char **arguments)
{
    if (argument_count < 2)
    {
        return USAGE;
    }
    const char *behaviour = arguments[1];
    if (strcmp(behaviour, "exit") == 0 && argument_count == 3)
    {
        return atoi(arguments[2]);
    }
    if (strcmp(behaviour, "signal") == 0 && argument_count == 3)
    {
        kill(getpid(), atoi(arguments[2]));
        return 1; // a signal it survived: not what the case asked for
    }
    if (strcmp(behaviour, "sleep") == 0 && argument_count == 3)
    {
        sleep((unsigned)atoi(arguments[2]));
        return 0;
    }
    if (strcmp(behaviour, "cwd") == 0 && argument_count == 3)
    {
        char directory[PATH_MAX];
        return getcwd(directory, sizeof(directory)) ? _write_file(arguments[2], directory) : 2;
    }
    if (strcmp(behaviour, "env") == 0 && argument_count == 4)
    {
        const char *value = getenv(arguments[2]);
        return _write_file(arguments[3], value ? value : "<unset>");
    }
    if (strcmp(behaviour, "fds") == 0 && argument_count == 3)
    {
        return _list_descriptors(arguments[2]);
    }
    if (strcmp(behaviour, "echo") == 0 && argument_count == 2)
    {
        char buffer[65536];
        for (;;)
        {
            ssize_t got = read(STDIN_FILENO, buffer, sizeof(buffer));
            if (got == 0)
            {
                return 0;
            }
            if (got < 0 || !_write_all(STDOUT_FILENO, buffer, (size_t)got))
            {
                return 2;
            }
        }
    }
    if (strcmp(behaviour, "bytes") == 0 && argument_count == 3)
    {
        long long total = atoll(arguments[2]);
        char buffer[65536];
        for (long long written = 0; written < total;)
        {
            size_t length = (size_t)(total - written < (long long)sizeof(buffer) ? total - written : (long long)sizeof(buffer));
            for (size_t index = 0; index < length; index++)
            {
                buffer[index] = (char)((written + (long long)index) % 251);
            }
            if (!_write_all(STDOUT_FILENO, buffer, length))
            {
                return 2;
            }
            written += (long long)length;
        }
        return 0;
    }
    if (strcmp(behaviour, "both") == 0 && argument_count == 3)
    {
        int count = atoi(arguments[2]);
        for (int line = 0; line < count; line++)
        {
            char text[32];
            int length = snprintf(text, sizeof(text), "out %d\n", line);
            _write_all(STDOUT_FILENO, text, (size_t)length);
            length = snprintf(text, sizeof(text), "err %d\n", line);
            _write_all(STDERR_FILENO, text, (size_t)length);
        }
        return 0;
    }
    if (strcmp(behaviour, "grandchild") == 0 && argument_count == 4)
    {
        pid_t grandchild = fork();
        if (grandchild == 0)
        {
            _list_descriptors(arguments[2]);
            sleep((unsigned)atoi(arguments[3]));
            _exit(0);
        }
        return grandchild > 0 ? 0 : 2;
    }
    if (strcmp(behaviour, "quiet-err") == 0 && argument_count == 3)
    {
        close(STDOUT_FILENO);
        sleep((unsigned)atoi(arguments[2]));
        return 0;
    }
    if (strcmp(behaviour, "print-after") == 0 && argument_count == 4)
    {
        usleep((useconds_t)atoi(arguments[2]) * 1000);
        return _write_all(STDOUT_FILENO, arguments[3], strlen(arguments[3])) ? 0 : 2;
    }
    if (strcmp(behaviour, "ignore-term") == 0 && argument_count == 4)
    {
        signal(SIGTERM, SIG_IGN);
        if (_write_pid(arguments[2]) != 0)
        {
            return 2;
        }
        sleep((unsigned)atoi(arguments[3]));
        return 0;
    }
    if (strcmp(behaviour, "count-term") == 0 && argument_count == 4)
    {
        return _count_signal(SIGTERM, arguments[2], atoi(arguments[3]));
    }
    if (strcmp(behaviour, "count-hup") == 0 && argument_count == 4)
    {
        return _count_signal(SIGHUP, arguments[2], atoi(arguments[3]));
    }
    if (strcmp(behaviour, "terminal") == 0 && argument_count == 3)
    {
        char open_ones[256];
        _descriptors_text(open_ones, sizeof(open_ones)); // before anything here opens one
        struct winsize window = {};
        struct termios modes = {};
        bool size_read = ioctl(STDIN_FILENO, TIOCGWINSZ, &window) == 0;
        bool modes_read = tcgetattr(STDIN_FILENO, &modes) == 0;
        int own = open("/dev/tty", O_RDWR); // only a process with a controlling terminal opens it
        if (own >= 0)
        {
            close(own);
        }
        char text[512];
        snprintf(text, sizeof(text), "terminals %d leader %d front %d controlling %d iutf8 %d size %dx%d %dx%d descriptors %s",
                 isatty(STDIN_FILENO) && isatty(STDOUT_FILENO) && isatty(STDERR_FILENO), getsid(0) == getpid() && getpgrp() == getpid(),
                 tcgetpgrp(STDIN_FILENO) == getpgrp(), own >= 0, modes_read && (modes.c_iflag & IUTF8) != 0, size_read ? window.ws_col : 0,
                 size_read ? window.ws_row : 0, size_read ? window.ws_xpixel : 0, size_read ? window.ws_ypixel : 0, open_ones);
        return _write_file(arguments[2], text);
    }
    if (strcmp(behaviour, "winch") == 0 && argument_count == 3)
    {
        int queue = -1;
        struct kevent event = {};
        struct winsize window = {};
        if (!_listen(SIGWINCH, arguments[2], &queue) || kevent(queue, nullptr, 0, &event, 1, nullptr) != 1 || ioctl(STDIN_FILENO, TIOCGWINSZ, &window) != 0)
        {
            return 2;
        }
        char text[64];
        snprintf(text, sizeof(text), "%dx%d %dx%d", window.ws_col, window.ws_row, window.ws_xpixel, window.ws_ypixel);
        return _write_file(arguments[2], text);
    }
    bool tree = strcmp(behaviour, "tree") == 0;
    bool ignoring = strcmp(behaviour, "tree-ignoring") == 0;
    bool leave = strcmp(behaviour, "leave") == 0;
    bool escape = strcmp(behaviour, "escape") == 0;
    if ((tree || ignoring || leave || escape) && argument_count == 4)
    {
        unsigned seconds = (unsigned)atoi(arguments[3]);
        if (_fork_grandchild(arguments[2], seconds, ignoring, escape) < 0)
        {
            return 2;
        }
        if (!leave)
        {
            sleep(seconds);
        }
        return 0;
    }
    return USAGE;
}
