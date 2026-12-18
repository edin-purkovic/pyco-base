// posix.cpp - what macOS and Linux share of the process module: the environment a child
// is given, the program found on its PATH, how its exit is read, and a terminal's master, modes and
// resize.

#include "internal.h"

#if defined(__APPLE__) || defined(__linux__)
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
extern char **environ;

namespace pyco
{
    namespace process
    {
        static_assert(SIGTERM == 15 && SIGINT == 2 && SIGHUP == 1 && SIGKILL == 9, "rules.cpp's _posix_signal_number writes POSIX's numbers");

        static uint32_t _name_length(const char *entry)
        {
            const char *equals = strchr(entry, '=');
            return equals ? (uint32_t)(equals - entry) : (uint32_t)strlen(entry);
        }

        static bool _same_name(const char *one, const char *other)
        {
            uint32_t length = _name_length(one);
            return _name_length(other) == length && strncmp(one, other, length) == 0; // exactly, as POSIX compares names
        }

        // An entry of the description's that a later one names: the later one decides.
        static bool _named_from(const spawn_description_t &description, uint32_t from, const char *entry)
        {
            for (uint32_t index = from; index < description.environment_count; index++)
            {
                if (description.environment[index] && _same_name(description.environment[index], entry))
                {
                    return true;
                }
            }
            return false;
        }

        // **One name, one entry**: the description's entries applied in order, as setenv and
        // unsetenv would be - a later entry for a name replaces an earlier one, and a removal after
        // a value removes it - so a lookup in the result has no first or last to choose between.
        bool _environment_merge(allocator_t *allocator, const char *const *own, uint32_t own_count, const spawn_description_t &description, _environment_t *environment)
        {
            uint32_t inherited = description.replace_environment ? 0 : own_count;
            uint32_t capacity = inherited + description.environment_count + 1;
            environment->entries = allocate_array<char *>(allocator, capacity);
            if (!environment->entries)
            {
                *environment = {}; // nothing to give back
                return false;
            }
            environment->capacity = capacity;
            environment->count = 0;
            for (uint32_t index = 0; index < inherited; index++)
            {
                if (!_named_from(description, 0, own[index]))
                {
                    environment->entries[environment->count++] = (char *)own[index]; // posix_spawn's type: it writes nothing
                }
            }
            for (uint32_t index = 0; index < description.environment_count; index++)
            {
                const char *entry = description.environment[index];
                if (entry && strchr(entry, '=') && !_named_from(description, index + 1, entry))
                {
                    environment->entries[environment->count++] = (char *)entry;
                }
            }
            environment->entries[environment->count] = nullptr;
            // **The child's PATH: its absolute entries alone**, unless the description keeps it as
            // given. The search reads it as merged (`search_path`), its other entries passed over and counted there.
            for (uint32_t index = 0; index < environment->count; index++)
            {
                if (strncmp(environment->entries[index], "PATH=", 5) != 0)
                {
                    continue;
                }
                environment->search_path = environment->entries[index] + 5;
                if (description.path_as_given)
                {
                    break;
                }
                if (!_path_absolute_only(allocator, environment->entries[index], false, &environment->path, &environment->path_bytes))
                {
                    free(allocator, environment->entries, sizeof(char *) * environment->capacity);
                    *environment = {}; // nothing to give back
                    return false;
                }
                if (environment->path)
                {
                    environment->entries[index] = environment->path;
                }
                else
                {
                    memmove(environment->entries + index, environment->entries + index + 1, sizeof(char *) * (environment->count - index)); // its zero with them
                    environment->count--;
                }
                break;
            }
            return true;
        }

        bool _environment_build(allocator_t *allocator, const spawn_description_t &description, _environment_t *environment)
        {
            uint32_t own_count = 0;
            while (environ && environ[own_count])
            {
                own_count++;
            }
            return _environment_merge(allocator, environ, own_count, description, environment);
        }

        void _environment_free(allocator_t *allocator, _environment_t *environment)
        {
            free(allocator, environment->entries, sizeof(char *) * environment->capacity);
            if (environment->path)
            {
                free(allocator, environment->path, environment->path_bytes);
            }
            *environment = {};
        }

        const char *_environment_path(const _environment_t &environment)
        {
            return environment.search_path ? environment.search_path : "/usr/bin:/bin"; // execvp's own when there is none
        }

        // **The program, found as the child will look for it**: a name without `/` on the PATH
        // the child is given - not ours, which is what posix_spawnp would search - and a path with
        // one taken from the child's directory, where exec would read it after the chdir. **Only a
        // PATH's absolute entries are searched**: an empty entry and a relative one
        // name the child's directory - often a folder the person opened, where a program planted
        // under the name would run with their rights - so each is passed over, counted in
        // `*skipped`, and an entry too long for `capacity` names nothing that can be started. The
        // answer for a name found nowhere is execvp's: EACCES if a file of that name was there and
        // might not be run, ENOENT otherwise.
        int32_t _resolve(const char *program, const char *path, const char *directory, char *resolved, size_t capacity, uint32_t *skipped)
        {
            *skipped = 0;
            if (!program[0])
            {
                return ENOENT;
            }
            if (strchr(program, '/'))
            {
                int written = program[0] != '/' && directory ? snprintf(resolved, capacity, "%s/%s", directory, program) : snprintf(resolved, capacity, "%s", program);
                return written >= 0 && (size_t)written < capacity ? 0 : ENAMETOOLONG; // whether it can be run, posix_spawn says
            }
            bool denied = false;
            const char *segment = path;
            for (;;)
            {
                const char *colon = strchr(segment, ':');
                size_t length = colon ? (size_t)(colon - segment) : strlen(segment);
                if (length == 0 || segment[0] != '/')
                {
                    (*skipped)++;
                }
                else if (length < capacity)
                {
                    int written = snprintf(resolved, capacity, "%.*s/%s", (int)length, segment, program);
                    struct stat information = {};
                    if (written >= 0 && (size_t)written < capacity && stat(resolved, &information) == 0 && S_ISREG(information.st_mode))
                    {
                        if (access(resolved, X_OK) == 0)
                        {
                            return 0;
                        }
                        denied = true;
                    }
                }
                if (!colon)
                {
                    return denied ? EACCES : ENOENT;
                }
                segment = colon + 1;
            }
        }

        int32_t _find_program(allocator_t *allocator, const char *program, char *resolved, size_t capacity, uint32_t *skipped)
        {
            PYCO_UNUSED(allocator); // Windows' reads the app's environment through it; here getenv answers in place
            *skipped = 0;
            if (!strchr(program, '/'))
            {
                const char *path = getenv("PATH");
                return _resolve(program, path ? path : "/usr/bin:/bin", nullptr, resolved, capacity, skipped); // execvp's default where there is none
            }
            int written = 0;
            if (program[0] == '/')
            {
                written = snprintf(resolved, capacity, "%s", program);
            }
            else
            {
                char directory[PATH_MAX];
                if (!getcwd(directory, sizeof(directory)))
                {
                    return errno;
                }
                written = snprintf(resolved, capacity, "%s/%s", directory, program);
            }
            if (written < 0 || (size_t)written >= capacity)
            {
                return ENAMETOOLONG;
            }
            struct stat information = {};
            if (stat(resolved, &information) != 0 || !S_ISREG(information.st_mode))
            {
                return ENOENT;
            }
            return access(resolved, X_OK) == 0 ? 0 : EACCES;
        }

        exit_t _ending_of_status(int status) { return WIFSIGNALED(status) ? exit_t{0, WTERMSIG(status), false} : exit_t{WEXITSTATUS(status), 0, false}; }

        exit_t _ending_of_info(const siginfo_t &info) { return info.si_code == CLD_EXITED ? exit_t{info.si_status, 0, false} : exit_t{0, info.si_status, false}; }

        // **Every descriptor of ours at 3 or above**: with the app's standard streams closed, pipe()
        // and open() take 0, 1 or 2. A child's end there is dup2'd onto its own number, and a
        // dup2(n, n) leaves close-on-exec as it was - on macOS (process_hazards shows it), and on a
        // libc that predates POSIX's later rule that it clears it - so the child starts with that
        // stream closed; and an end of ours there would be overwritten in a child by a stream's dup2.
        // Moved up, as libuv moves them.
        int32_t _lift(int32_t *descriptor)
        {
            if (*descriptor < 0 || *descriptor > STDERR_FILENO)
            {
                return 0;
            }
            int32_t lifted = fcntl(*descriptor, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            int32_t error = lifted < 0 ? errno : 0;
            close(*descriptor);
            *descriptor = lifted;
            return error;
        }

        // The master ours, non-blocking, close-on-exec from the start (posix_openpt takes O_CLOEXEC:
        // no window, as a pipe on macOS has), and lifted.
        int32_t _open_master(int32_t *master, char *name, size_t capacity)
        {
            *master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
            int32_t lifted = *master >= 0 ? _lift(master) : 0;
            bool made = *master >= 0 && grantpt(*master) == 0 && unlockpt(*master) == 0 && ptsname_r(*master, name, capacity) == 0 &&
                        fcntl(*master, F_SETFL, fcntl(*master, F_GETFL) | O_NONBLOCK) == 0;
            if (!made)
            {
                int32_t error = lifted ? lifted : errno;
                if (*master >= 0)
                {
                    close(*master);
                }
                *master = -1;
                return error;
            }
            return 0;
        }

        // The kernel's modes stay - canonical input, echo, signals from ^C and ^Z - with IUTF8 added.
        int32_t _terminal_modes(int32_t descriptor, const terminal_size_t &size)
        {
            struct termios modes = {};
            struct winsize window = {size.rows ? size.rows : TERMINAL_ROWS, size.columns ? size.columns : TERMINAL_COLUMNS, size.width, size.height};
            if (tcgetattr(descriptor, &modes) != 0)
            {
                return errno;
            }
            modes.c_iflag |= IUTF8;
            return tcsetattr(descriptor, TCSANOW, &modes) == 0 && ioctl(descriptor, TIOCSWINSZ, &window) == 0 ? 0 : errno;
        }

        bool _resize(_process_slot_t *slot, const terminal_size_t &size)
        {
            struct winsize window = {size.rows ? size.rows : TERMINAL_ROWS, size.columns ? size.columns : TERMINAL_COLUMNS, size.width, size.height};
            return ioctl(slot->streams[(uint32_t)stream_t::output].io.descriptor, TIOCSWINSZ, &window) == 0; // the kernel signals the program in front
        }
    } // namespace process
} // namespace pyco
#endif
