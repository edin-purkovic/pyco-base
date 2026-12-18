// pyco-git-tests - the git library, headless. Exit 0 on pass, every allocation leak-checked.
//
// The rules that need no git first, on bytes of the suite's own: `git version`'s words and the floor, rev-parse's
// four lines, blame's C-quoting undone, the environment a git child is given. Then git itself, on fixture
// repositories the suite makes in its scratch directory: create at the floor and refused below it, open from a
// work tree's root, a subdirectory, a linked worktree, a submodule and a SHA-256 repository, answered quietly outside
// every work tree and refused at a failure, and a hook's environment that would point every command elsewhere removed.
//
// **Its git runs on a configuration of nothing but the suite's own**: HOME and
// XDG_CONFIG_HOME in the scratch directory, no global or system configuration or attributes, GIT_CEILING_DIRECTORIES
// at the scratch root, fixed identities and dates. No git of at least 2.38 on PATH fails the suite, in words.
//
// Ignore rules and the walk against git itself: rule files and paths from a grammar asked of
// `check-ignore` and of filesystem's rules, twenty seeds a run at both folds - the rest is tests/git/ignore_fuzz.cmake's
// - and trees asked of `ls-files` and of the walk. `pyco-git-tests --ignore-seeds FIRST COUNT` runs the fuzz alone.

#include "pyco_git.h"
#include "../../pyco_base/git/internal.h"
#include "../../pyco_base/src/internal.h" // the matcher's prefilter, asked against every rule as before it
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include "../peak_memory.h"        // the line at exit with the run's peak memory
#include "../refusing_allocator.h" // an allocator that refuses on cue and counts what it handed out

using namespace pyco;

static uint64_t g_checks; // 64 bits, as a long fuzz makes billions
static uint64_t g_failures;
static allocator_t *g_allocator;

#define CHECK(expression)                                                \
    do                                                                   \
    {                                                                    \
        g_checks++;                                                      \
        if (!(expression))                                               \
        {                                                                \
            g_failures++;                                                \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expression); \
        }                                                                \
    } while (0)

// ---- the scratch directory, the isolation and the fixtures ----

static char g_scratch[PATH_MAX];       // the suite's own: <preferences>/git-tests-<pid>, its real path
static process::context_t g_processes; // the fixtures' git, apart from the library's

static void _join(char *path, size_t capacity, const char *directory, const char *name) { snprintf(path, capacity, "%s/%s", directory, name); }

// Every git the suite starts - the fixtures' and the library's - sees the suite's configuration alone.
static void _isolate()
{
    char path[PATH_MAX];
    _join(path, sizeof(path), g_scratch, "home");
    filesystem::make_directory(path);
    setenv("HOME", path, 1);
    _join(path, sizeof(path), g_scratch, "config");
    filesystem::make_directory(path);
    setenv("XDG_CONFIG_HOME", path, 1);
    setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);
    setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
    setenv("GIT_ATTR_NOSYSTEM", "1", 1);
    setenv("GIT_CEILING_DIRECTORIES", g_scratch, 1);
    setenv("GIT_AUTHOR_NAME", "Author", 1);
    setenv("GIT_AUTHOR_EMAIL", "author@example.com", 1);
    setenv("GIT_AUTHOR_DATE", "2001-01-01T00:00:00Z", 1);
    setenv("GIT_COMMITTER_NAME", "Committer", 1);
    setenv("GIT_COMMITTER_EMAIL", "committer@example.com", 1);
    setenv("GIT_COMMITTER_DATE", "2001-01-01T00:00:00Z", 1);
}

// git with these arguments in `directory`, to its end; its output's first line into `output` when asked. -> its exit
// code, -1 when it could not be run.
static int32_t _git(const char *directory, const char *const *arguments, uint32_t count, char *output = nullptr, size_t capacity = 0)
{
    const char *argv[24] = {"git"};
    for (uint32_t index = 0; index < count && index + 1 < PYCO_COUNT_OF(argv); index++)
    {
        argv[index + 1] = arguments[index];
    }
    process::spawn_description_t description = {};
    description.arguments = argv;
    description.argument_count = count + 1;
    description.directory = directory;
    description.output = output ? process::stream_mode_t::pipe : process::stream_mode_t::null;
    description.timeout = 30.0;
    process::process_t child = process::spawn(g_processes, description);
    if (!handle_is_valid(child.handle))
    {
        return -1;
    }
    size_t taken = 0;
    while (output && !process::at_end(g_processes, child, process::stream_t::output))
    {
        process::wait_output(g_processes, child, 1.0);
        char chunk[4096];
        for (uint32_t got = process::read(g_processes, child, process::stream_t::output, chunk, sizeof(chunk)); got; got = process::read(g_processes, child, process::stream_t::output, chunk, sizeof(chunk)))
        {
            size_t kept = taken + 1 < capacity ? minimum((size_t)got, capacity - 1 - taken) : 0;
            memcpy(output + taken, chunk, kept);
            taken += kept;
        }
    }
    if (output)
    {
        output[taken] = 0;
        output[strcspn(output, "\n")] = 0;
    }
    process::exit_t ending = {};
    bool ended = process::wait(g_processes, child, 30.0, &ending);
    process::release(g_processes, child);
    return ended && !ending.signal ? ending.code : -1;
}

// git with these arguments in `directory`, `environment` over the suite's, to its end, its output thrown away: -> its
// exit code, -1 when it could not be run.
static int32_t _git_in(const char *directory, const char *const *arguments, uint32_t count, const char *const *environment, uint32_t environment_count)
{
    const char *argv[24] = {"git"};
    for (uint32_t index = 0; index < count && index + 1 < PYCO_COUNT_OF(argv); index++)
    {
        argv[index + 1] = arguments[index];
    }
    process::spawn_description_t description = {};
    description.arguments = argv;
    description.argument_count = count + 1;
    description.environment = environment;
    description.environment_count = environment_count;
    description.directory = directory;
    description.timeout = 30.0;
    process::process_t child = process::spawn(g_processes, description);
    if (!handle_is_valid(child.handle))
    {
        return -1;
    }
    process::exit_t ending = {};
    bool ended = process::wait(g_processes, child, 30.0, &ending);
    process::release(g_processes, child);
    return ended && !ending.signal ? ending.code : -1;
}

// git's whole output, its lines joined by '|': -> its exit code.
static int32_t _git_lines(const char *directory, const char *const *arguments, uint32_t count, char *output, size_t capacity)
{
    const char *argv[24] = {"git"};
    for (uint32_t index = 0; index < count && index + 1 < PYCO_COUNT_OF(argv); index++)
    {
        argv[index + 1] = arguments[index];
    }
    process::spawn_description_t description = {};
    description.arguments = argv;
    description.argument_count = count + 1;
    description.directory = directory;
    description.output = process::stream_mode_t::pipe;
    description.timeout = 30.0;
    process::process_t child = process::spawn(g_processes, description);
    if (!handle_is_valid(child.handle))
    {
        return -1;
    }
    size_t taken = 0;
    while (!process::at_end(g_processes, child, process::stream_t::output))
    {
        process::wait_output(g_processes, child, 1.0);
        char chunk[4096];
        for (uint32_t got = process::read(g_processes, child, process::stream_t::output, chunk, sizeof(chunk)); got; got = process::read(g_processes, child, process::stream_t::output, chunk, sizeof(chunk)))
        {
            size_t kept = taken + 1 < capacity ? minimum((size_t)got, capacity - 1 - taken) : 0;
            memcpy(output + taken, chunk, kept);
            taken += kept;
        }
    }
    output[taken] = 0;
    for (char *at = output; *at; at++)
    {
        *at = *at == '\n' ? '|' : *at;
    }
    process::exit_t ending = {};
    bool ended = process::wait(g_processes, child, 30.0, &ending);
    process::release(g_processes, child);
    return ended && !ending.signal ? ending.code : -1;
}

// A repository at <scratch>/<name> with one commit; its real path into `path`. -> true when git made it.
static bool _repository(const char *name, char *path, size_t capacity, const char *format = "sha1")
{
    char made[PATH_MAX];
    _join(made, sizeof(made), g_scratch, name);
    char object_format[32];
    snprintf(object_format, sizeof(object_format), "--object-format=%s", format);
    const char *init[] = {"init", "-q", "-b", "main", "--template=", object_format, made};
    char file[PATH_MAX];
    _join(file, sizeof(file), made, "file.txt");
    bool ok = _git(g_scratch, init, PYCO_COUNT_OF(init)) == 0 && filesystem::write_text(file, "one\n");
    const char *add[] = {"add", "file.txt"};
    const char *commit[] = {"commit", "-q", "-m", "first"};
    ok = ok && _git(made, add, PYCO_COUNT_OF(add)) == 0 && _git(made, commit, PYCO_COUNT_OF(commit)) == 0;
    return ok && realpath(made, path) && strlen(path) < capacity;
}

static bool _same(const char *found, const char *expected) { return found && expected && strcmp(found, expected) == 0; }

// ---- the rules that need no git ----

static void test_version_rules()
{
    using namespace git;
    version_t version = {};
    const char *apple = "git version 2.50.1 (Apple Git-155)\n";
    CHECK(_version_parse(apple, strlen(apple), &version) && version.major == 2 && version.minor == 50 && version.patch == 1);
    const char *windows = "git version 2.45.1.windows.1\n";
    CHECK(_version_parse(windows, strlen(windows), &version) && version.major == 2 && version.minor == 45 && version.patch == 1);
    const char *candidate = "git version 2.36.0.rc2";
    CHECK(_version_parse(candidate, strlen(candidate), &version) && version.minor == 36 && version.patch == 0);
    const char *two = "git version 2.36\n";
    CHECK(_version_parse(two, strlen(two), &version) && version.major == 2 && version.minor == 36 && version.patch == 0);
    const char *refused[] = {"", "git version", "git version x.1", "git version 2", "version 2.36.0", "git version 2.x", "git version .36.0", "git version 1234567890.1", "git version 2.1234567890", "git version 12345678901.0"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(refused); index++)
    {
        version = {7, 7, 7};
        CHECK(!_version_parse(refused[index], strlen(refused[index]), &version) && version.major == 7);
    }
    CHECK(_version_at_least({2, 38, 0}, MINIMUM_VERSION) && _version_at_least({2, 38, 1}, MINIMUM_VERSION) && _version_at_least({2, 100, 0}, MINIMUM_VERSION) && _version_at_least({3, 0, 0}, MINIMUM_VERSION));
    CHECK(!_version_at_least({2, 37, 9}, MINIMUM_VERSION) && !_version_at_least({2, 36, 0}, MINIMUM_VERSION) && !_version_at_least({1, 99, 99}, MINIMUM_VERSION) && !_version_at_least({2, 34, 1}, MINIMUM_VERSION));
}

static void test_discovery_rules()
{
    using namespace git;
    _discovered_t found = {};
    const char *plain = "/w/project\n/w/project/.git\n/w/project/.git\nsha1\n";
    CHECK(_discovery_parse(plain, strlen(plain), &found) && found.object_format == object_format_t::sha1);
    CHECK(found.root.length == 10 && memcmp(found.root.data, "/w/project", 10) == 0 && found.git_directory.length == 15 && found.common_directory.length == 15);
    const char *linked = "/w/linked\n/w/project/.git/worktrees/linked\n/w/project/.git\nsha256\n";
    CHECK(_discovery_parse(linked, strlen(linked), &found) && found.object_format == object_format_t::sha256 && found.common_directory.length == 15);
    const char *windows = "C:/w/project\r\nC:/w/project/.git\r\nC:/w/project/.git\r\nsha1\r\n";
    CHECK(_discovery_parse(windows, strlen(windows), &found) && found.root.length == 12 && found.object_format == object_format_t::sha1);
    const char *refused[] = {
        "/w\n/w/.git\nsha1\n",                         // three lines
        "/w/a\nb\n/w/a\nb/.git\n/w/a\nb/.git\nsha1\n", // a path with a newline: more than four
        "/w\n/w/.git\n/w/.git\nsha1\n/w\n",            // four good lines, and more: the answer is not the four asked for
        "w\n/w/.git\n/w/.git\nsha1\n",                 // a relative path
        "/w\n\n/w/.git\nsha1\n",                       // an empty line
        "/w\n/w/.git\n/w/.git\nsha512\n",              // a format git does not name
        "/w\n/w/.git\n/w/.git\nsha1",                  // the last line unended
        "",
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(refused); index++)
    {
        CHECK(!_discovery_parse(refused[index], strlen(refused[index]), &found));
    }
}

static void test_unquote_rules()
{
    using namespace git;
    char out[64];
    size_t length = 0;
    const char *plain = "a b.txt";
    CHECK(_unquote(plain, strlen(plain), out, &length) && length == 7 && memcmp(out, "a b.txt", 7) == 0);
    // blame's own, with core.quotePath at its default: the é's two bytes in octal, the newline escaped
    const char *blamed = "\"n\\303\\251w\\nline.txt\"";
    CHECK(_unquote(blamed, strlen(blamed), out, &length) && length == 13 && memcmp(out, "n\xc3\xa9w\nline.txt", 13) == 0);
    // and with core.quotePath off: the é raw, the name still quoted for its newline
    const char *raw = "\"n\xc3\xa9w\\nline.txt\"";
    CHECK(_unquote(raw, strlen(raw), out, &length) && length == 13 && memcmp(out, "n\xc3\xa9w\nline.txt", 13) == 0);
    const char *escapes = "\"\\a\\b\\t\\n\\v\\f\\r\\\"\\\\\\001\\377\"";
    CHECK(_unquote(escapes, strlen(escapes), out, &length) && length == 11 && memcmp(out, "\a\b\t\n\v\f\r\"\\\x01\xff", 11) == 0); // \000 refused: test_quoted_rules
    const char *empty = "\"\"";
    CHECK(_unquote(empty, strlen(empty), out, &length) && length == 0);
    const char *refused[] = {"\"abc", "\"a\\qb\"", "\"a\\40b\"", "\"a\"b\"", "\"\\\"", "\"a\\400\"", "\""};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(refused); index++)
    {
        CHECK(!_unquote(refused[index], strlen(refused[index]), out, &length));
    }
}

static bool _has(const git::_environment_t &environment, const char *entry)
{
    for (uint32_t index = 0; index < environment.count; index++)
    {
        if (strcmp(environment.entries[index], entry) == 0)
        {
            return true;
        }
    }
    return false;
}

// Whether an entry names `name` - "NAME=..." or the bare name of a removal.
static bool _names(const git::_environment_t &environment, const char *name)
{
    size_t length = strlen(name);
    for (uint32_t index = 0; index < environment.count; index++)
    {
        const char *entry = environment.entries[index];
        if (strncmp(entry, name, length) == 0 && (entry[length] == '=' || entry[length] == 0))
        {
            return true;
        }
    }
    return false;
}

// The child's environment: the removals, the person's pairs below their count removed and no
// more, the stops after them all - two variables and five pairs, the hooks path's value the one handed in - and no PATH
// entry: the child's PATH is process's rule, its absolute entries alone.
static void test_environment_rules()
{
    using namespace git;
    const char *removed[] = {"GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY", "GIT_ALTERNATE_OBJECT_DIRECTORIES", "GIT_COMMON_DIR", "GIT_NAMESPACE", "GIT_PREFIX", "GIT_CONFIG_PARAMETERS", "GIT_CONFIG_COUNT"};
    const char *fixed[] = {"GIT_TERMINAL_PROMPT=0", "GIT_NO_LAZY_FETCH=1", "GIT_ALLOW_PROTOCOL=no_protocol"};
    const char *hooks = "GIT_CONFIG_VALUE_2=/opt/git/bin/git";
    const char *stops[] = {"GIT_CONFIG_COUNT=5", "GIT_CONFIG_KEY_0=safe.bareRepository", "GIT_CONFIG_VALUE_0=explicit", "GIT_CONFIG_KEY_1=core.fsmonitor", "GIT_CONFIG_VALUE_1=false",
                           "GIT_CONFIG_KEY_2=core.hooksPath", "GIT_CONFIG_KEY_3=fetch.bundleURI", "GIT_CONFIG_VALUE_3=", "GIT_CONFIG_KEY_4=mailmap.file", "GIT_CONFIG_VALUE_4=", hooks};
    const uint32_t base = PYCO_COUNT_OF(removed) + PYCO_COUNT_OF(fixed) + PYCO_COUNT_OF(stops);
    _environment_t environment = {};
    _environment_make(nullptr, hooks, nullptr, &environment);
    bool every = environment.count == base;
    for (uint32_t index = 0; index < PYCO_COUNT_OF(removed); index++)
    {
        every = every && _has(environment, removed[index]);
    }
    for (uint32_t index = 0; index < PYCO_COUNT_OF(fixed); index++)
    {
        every = every && _has(environment, fixed[index]);
    }
    for (uint32_t index = 0; index < PYCO_COUNT_OF(stops); index++)
    {
        every = every && _has(environment, stops[index]);
    }
    CHECK(every && !_names(environment, "PATH"));
    // the stops come after every removal: the one-name rule makes the later entry the child's
    bool after = true;
    for (uint32_t index = 0; index < environment.count; index++)
    {
        after = after && (strcmp(environment.entries[index], "GIT_CONFIG_COUNT") != 0 || index < environment.count - PYCO_COUNT_OF(stops));
    }
    CHECK(after && strcmp(environment.entries[environment.count - PYCO_COUNT_OF(stops)], "GIT_CONFIG_COUNT=5") == 0 && strcmp(environment.entries[environment.count - 1], hooks) == 0);
    _environment_make("3", hooks, nullptr, &environment);
    CHECK(environment.count == base + 6 && _has(environment, "GIT_CONFIG_KEY_0") && _has(environment, "GIT_CONFIG_VALUE_2") && !_has(environment, "GIT_CONFIG_KEY_3"));
    _environment_make("100000", hooks, nullptr, &environment); // the first _CONFIG_PAIRS; the count is ours, so the rest are inert
    CHECK(environment.count == base + 2 * _CONFIG_PAIRS && _has(environment, "GIT_CONFIG_VALUE_63"));
    const char *not_counts[] = {"", "x", "3x", "-1"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(not_counts); index++)
    {
        _environment_make(not_counts[index], hooks, nullptr, &environment);
        CHECK(environment.count == base);
    }
}

// open's one reading of git's words: the C locale's "no work tree" in each of its forms, and what is not one
// - a `.git` file naming nowhere, git refusing a repository, a translation, nothing.
static void test_no_work_tree_rules()
{
    CHECK(git::_no_work_tree_said("fatal: not a git repository (or any of the parent directories): .git\n"));
    CHECK(git::_no_work_tree_said("fatal: not a git repository (or any parent up to mount point /Volumes)\nStopping at filesystem boundary (GIT_DISCOVERY_ACROSS_FILESYSTEM not set).\n"));
    CHECK(git::_no_work_tree_said("fatal: this operation must be run in a work tree\n"));
    CHECK(git::_no_work_tree_said("fatal: cannot use bare repository '/x/inner' (safe.bareRepository is 'explicit')\n"));
    CHECK(!git::_no_work_tree_said("fatal: not a git repository: /work/project/.git/worktrees/gone\n"));
    CHECK(!git::_no_work_tree_said("fatal: detected dubious ownership in repository at '/work/project'\n"));
    CHECK(!git::_no_work_tree_said("fatal: Kein Git-Repository (oder irgendeines der Elternverzeichnisse): .git\n"));
    CHECK(!git::_no_work_tree_said("") && !git::_no_work_tree_said(nullptr));
}

// Counts what is logged at error: an answer that is no failure logs nothing.
static void _count_errors(void *user_data, log_level_t level, const char *message)
{
    PYCO_UNUSED(message);
    if (level == log_level_t::error)
    {
        (*(uint32_t *)user_data)++;
    }
}

// ---- git itself ----

static void _script(const char *path, const char *text)
{
    filesystem::write_text(path, text);
    chmod(path, 0755);
}

// create at the floor, and refused - in words that say why - for a git below it, a program that names no version,
// one that cannot be started, and no git on PATH.
static void test_create()
{
    git::context_t context = git::create({.allocator = g_allocator});
    CHECK(git::is_valid(context));
    git::version_t version = git::version(context);
    CHECK(git::_version_at_least(version, git::MINIMUM_VERSION));
    git::destroy(context);
    CHECK(!git::is_valid(context));

    char old[PATH_MAX];
    _join(old, sizeof(old), g_scratch, "old-git");
    _script(old, "#!/bin/sh\necho 'git version 2.37.9'\n"); // 2.36's forms, but no safe.bareRepository: below the floor
    context = git::create({.allocator = g_allocator, .program = old});
    CHECK(!git::is_valid(context) && strstr(error(), "2.37.9") && strstr(error(), "older than 2.38") && strstr(error(), "safe.bareRepository"));

    char odd[PATH_MAX];
    _join(odd, sizeof(odd), g_scratch, "odd-git");
    _script(odd, "#!/bin/sh\necho 'hello'\n");
    context = git::create({.allocator = g_allocator, .program = odd});
    CHECK(!git::is_valid(context) && strstr(error(), "names no git version") && strstr(error(), "hello"));

    char missing[PATH_MAX];
    _join(missing, sizeof(missing), g_scratch, "no-such-git");
    context = git::create({.allocator = g_allocator, .program = missing});
    CHECK(!git::is_valid(context) && strstr(error(), "could not be started"));

    // no git on PATH: a PATH of one empty directory
    char empty[PATH_MAX];
    _join(empty, sizeof(empty), g_scratch, "empty-path");
    filesystem::make_directory(empty);
    char *path = string_duplicate(g_allocator, getenv("PATH") ? getenv("PATH") : "");
    setenv("PATH", empty, 1);
    context = git::create({.allocator = g_allocator});
    CHECK(!git::is_valid(context) && strstr(error(), "no `git` found on PATH") && !strstr(error(), "not searched"));
    // ... and with entries that were not searched, how many
    char passed_over[PATH_MAX + 16];
    snprintf(passed_over, sizeof(passed_over), ":bin:%s:.", empty);
    setenv("PATH", passed_over, 1);
    context = git::create({.allocator = g_allocator});
    CHECK(!git::is_valid(context) && strstr(error(), "no `git` found on PATH; 3 empty or relative entries were not searched"));
    setenv("PATH", path, 1);
    free(g_allocator, path, strlen(path) + 1);

    // a relative program: made absolute against the app's working directory when the context is made
    char here[PATH_MAX];
    bool moved = getcwd(here, sizeof(here)) && chdir(g_scratch) == 0;
    context = git::create({.allocator = g_allocator, .program = "./old-git"}); // the 2.37 stand-in above, from here
    CHECK(moved && !git::is_valid(context) && strstr(error(), g_scratch) && strstr(error(), "/./old-git") && strstr(error(), "2.37.9"));
    CHECK(moved && chdir(here) == 0);
}

// **A repository's own `git` never runs**: with an empty entry first on the app's PATH - a shell's
// stray `:` - and a relative one after it, a context made there and a repository opened that holds an executable `git`
// at its root and in `bin`: the git the context found when it was made runs, never the repository's, which would
// leave its mark outside the repository.
static void test_program_outside_repository()
{
    char root[PATH_MAX];
    CHECK(_repository("planted", root, sizeof(root)));
    char mark[PATH_MAX];
    _join(mark, sizeof(mark), g_scratch, "planted-git-ran");
    char planted_text[PATH_MAX + 64];
    snprintf(planted_text, sizeof(planted_text), "#!/bin/sh\necho \"$@\" >> '%s'\nexit 1\n", mark);
    char planted[PATH_MAX];
    _join(planted, sizeof(planted), root, "git");
    _script(planted, planted_text);
    char bin[PATH_MAX];
    _join(bin, sizeof(bin), root, "bin");
    filesystem::make_directory(bin);
    _join(planted, sizeof(planted), bin, "git");
    _script(planted, planted_text);

    char *path = string_duplicate(g_allocator, getenv("PATH") ? getenv("PATH") : "");
    size_t capacity = strlen(path) + 8;
    char *opened = (char *)allocate(g_allocator, capacity);
    snprintf(opened, capacity, ":bin:%s", path);
    setenv("PATH", opened, 1);
    git::context_t context = git::create({.allocator = g_allocator});
    bool no_work_tree = true;
    git::repository_t repository = git::is_valid(context) ? git::open(context, root, &no_work_tree) : git::repository_t{};
    setenv("PATH", path, 1);
    free(g_allocator, opened, capacity);
    free(g_allocator, path, strlen(path) + 1);
    CHECK(git::is_valid(context) && git::is_valid(context, repository) && !no_work_tree);
    CHECK(!filesystem::exists(mark));
    if (filesystem::exists(mark))
    {
        filesystem::remove(mark);
    }
    git::destroy(context);
}

// open from a work tree's root and a subdirectory, a linked worktree, a submodule and a SHA-256 repository - each
// where git says - and no work tree, quietly, outside every one, at a bare repository and in a .git directory; a
// failure refused in words, in any language git speaks.
static void test_open(git::context_t context)
{
    char main_root[PATH_MAX];
    CHECK(_repository("main", main_root, sizeof(main_root)));
    char expected[PATH_MAX];
    git::repository_t repository = git::open(context, main_root);
    CHECK(git::is_valid(context, repository) && _same(git::root(context, repository), main_root));
    _join(expected, sizeof(expected), main_root, ".git");
    CHECK(_same(git::git_directory(context, repository), expected) && _same(git::common_directory(context, repository), expected));
    CHECK(git::object_format(context, repository) == git::object_format_t::sha1 && git::object_name_length(context, repository) == 40);
    git::close(context, repository);
    CHECK(!git::is_valid(context, repository) && !git::root(context, repository) && git::object_name_length(context, repository) == 0);

    char deep[PATH_MAX];
    _join(deep, sizeof(deep), main_root, "a/b");
    filesystem::make_directory(deep);
    repository = git::open(context, deep);
    CHECK(_same(git::root(context, repository), main_root));
    git::close(context, repository);

    // a linked worktree: its own git directory, the main one's common directory
    char linked[PATH_MAX];
    _join(linked, sizeof(linked), g_scratch, "linked");
    const char *worktree[] = {"worktree", "add", "-q", linked};
    CHECK(_git(main_root, worktree, PYCO_COUNT_OF(worktree)) == 0);
    char linked_real[PATH_MAX];
    CHECK(realpath(linked, linked_real) != nullptr);
    repository = git::open(context, linked_real);
    CHECK(_same(git::root(context, repository), linked_real));
    _join(expected, sizeof(expected), main_root, ".git/worktrees/linked");
    CHECK(_same(git::git_directory(context, repository), expected));
    _join(expected, sizeof(expected), main_root, ".git");
    CHECK(_same(git::common_directory(context, repository), expected));
    git::close(context, repository);

    // a submodule: its .git a file naming .git/modules/<name> in the repository around it
    char submodule_source[PATH_MAX];
    CHECK(_repository("submodule-source", submodule_source, sizeof(submodule_source)));
    char top[PATH_MAX];
    CHECK(_repository("top", top, sizeof(top)));
    const char *add[] = {"-c", "protocol.file.allow=always", "submodule", "add", "-q", submodule_source, "inner"};
    CHECK(_git(top, add, PYCO_COUNT_OF(add)) == 0);
    char inner[PATH_MAX];
    _join(inner, sizeof(inner), top, "inner");
    repository = git::open(context, inner);
    CHECK(_same(git::root(context, repository), inner));
    _join(expected, sizeof(expected), top, ".git/modules/inner");
    CHECK(_same(git::git_directory(context, repository), expected) && _same(git::common_directory(context, repository), expected));
    git::close(context, repository);

    char wide[PATH_MAX];
    CHECK(_repository("wide", wide, sizeof(wide), "sha256"));
    repository = git::open(context, wide);
    CHECK(git::object_format(context, repository) == git::object_format_t::sha256 && git::object_name_length(context, repository) == 64);
    git::close(context, repository);

    // outside every work tree is an answer, not a failure - under the ceiling, a bare repository, a .git
    // directory itself: invalid, no work tree, error() untouched and nothing logged
    relay_error("untouched"); // sets error() without logging
    uint32_t logged = 0;
    CHECK(log_add_sink({_count_errors, &logged}));
    char outside[PATH_MAX];
    _join(outside, sizeof(outside), g_scratch, "outside");
    filesystem::make_directory(outside);
    bool no_work_tree = false;
    repository = git::open(context, outside, &no_work_tree);
    CHECK(!git::is_valid(context, repository) && no_work_tree && strcmp(error(), "untouched") == 0);
    char bare[PATH_MAX];
    _join(bare, sizeof(bare), g_scratch, "bare.git");
    const char *init_bare[] = {"init", "-q", "--bare", "--template=", bare};
    CHECK(_git(g_scratch, init_bare, PYCO_COUNT_OF(init_bare)) == 0);
    no_work_tree = false;
    repository = git::open(context, bare, &no_work_tree);
    CHECK(!git::is_valid(context, repository) && no_work_tree && strcmp(error(), "untouched") == 0);
    _join(expected, sizeof(expected), main_root, ".git");
    no_work_tree = false;
    repository = git::open(context, expected, &no_work_tree);
    CHECK(!git::is_valid(context, repository) && no_work_tree && strcmp(error(), "untouched") == 0);
    CHECK(!git::is_valid(context, git::open(context, outside)) && strcmp(error(), "untouched") == 0); // asked without the flag: the same quiet answer
    CHECK(logged == 0);
    log_remove_sink(&logged);

    // ... and a failure is one, with the flag false whatever it held: no directory, a `.git` file naming nowhere (git's
    // "not a git repository: <path>", which has no "("), and git gone from PATH since the context was made
    no_work_tree = true;
    repository = git::open(context, "", &no_work_tree);
    CHECK(!git::is_valid(context, repository) && !no_work_tree && strstr(error(), "no directory"));
    char broken[PATH_MAX];
    _join(broken, sizeof(broken), g_scratch, "broken-link");
    filesystem::make_directory(broken);
    char broken_link[PATH_MAX];
    _join(broken_link, sizeof(broken_link), broken, ".git");
    char nowhere[PATH_MAX + 16];
    snprintf(nowhere, sizeof(nowhere), "gitdir: %s/nowhere\n", g_scratch);
    CHECK(filesystem::write_text(broken_link, nowhere));
    no_work_tree = true;
    repository = git::open(context, broken, &no_work_tree);
    CHECK(!git::is_valid(context, repository) && !no_work_tree && strstr(error(), "not a git repository: "));
    // git gone after its context was made: the context holds the path it found, so a git that cannot be
    // started at open is one removed - here a stand-in that hands everything to the real one - not a PATH changed
    char gone[PATH_MAX];
    _join(gone, sizeof(gone), g_scratch, "gone-git");
    _script(gone, "#!/bin/sh\nexec git \"$@\"\n");
    git::context_t gone_context = git::create({.allocator = g_allocator, .program = gone});
    CHECK(git::is_valid(gone_context) && filesystem::remove(gone));
    no_work_tree = true;
    repository = git::open(gone_context, main_root, &no_work_tree);
    CHECK(!git::is_valid(gone_context, repository) && !no_work_tree && strstr(error(), "git::open"));
    git::destroy(gone_context);

    // **in any language**: git's words are read in the C locale. A stub git that answers rev-parse in German unless
    // LC_ALL=C is set, asked with the app in a German locale - its "no work tree" is still the miss.
    char stub[PATH_MAX];
    _join(stub, sizeof(stub), g_scratch, "translating-git");
    _script(stub, "#!/bin/sh\n"
                  "for argument in \"$@\"; do\n"
                  "    if [ \"$argument\" = version ]; then echo 'git version 2.50.1'; exit 0; fi\n"
                  "done\n"
                  "if [ \"$LC_ALL\" = C ]; then\n"
                  "    echo 'fatal: not a git repository (or any of the parent directories): .git' >&2\n"
                  "else\n"
                  "    echo 'fatal: Kein Git-Repository (oder irgendeines der Elternverzeichnisse): .git' >&2\n"
                  "fi\n"
                  "exit 128\n");
    git::context_t translating = git::create({.allocator = g_allocator, .program = stub});
    CHECK(git::is_valid(translating));
    const char *locale = getenv("LC_ALL");
    char *kept_locale = locale ? string_duplicate(g_allocator, locale) : nullptr;
    setenv("LC_ALL", "de_DE.UTF-8", 1);
    relay_error("untouched");
    no_work_tree = false;
    repository = git::open(translating, outside, &no_work_tree);
    CHECK(!git::is_valid(translating, repository) && no_work_tree && strcmp(error(), "untouched") == 0);
    if (kept_locale)
    {
        setenv("LC_ALL", kept_locale, 1);
        free(g_allocator, kept_locale, strlen(kept_locale) + 1);
    }
    else
    {
        unsetenv("LC_ALL");
    }
    git::destroy(translating);

    // one held when the context is destroyed is let go with it: the leak check says so
    repository = git::open(context, main_root);
    CHECK(git::is_valid(context, repository));
}

// **A hook's environment is no git child's.** Each variable is first shown to change what plain git answers - so
// that its absence from the library's answer is asked of a hazard that is there - and then open answers as if the
// app's environment were clean.
static void test_environment(git::context_t context)
{
    char made[PATH_MAX];
    char main_root[PATH_MAX];
    char top[PATH_MAX];
    _join(made, sizeof(made), g_scratch, "main");
    CHECK(realpath(made, main_root) != nullptr);
    _join(made, sizeof(made), g_scratch, "top");
    CHECK(realpath(made, top) != nullptr);
    char top_git[PATH_MAX];
    _join(top_git, sizeof(top_git), top, ".git");
    char answer[PATH_MAX];

    setenv("GIT_DIR", top_git, 1);
    const char *git_directory[] = {"rev-parse", "--absolute-git-dir"};
    CHECK(_git(main_root, git_directory, PYCO_COUNT_OF(git_directory), answer, sizeof(answer)) == 0 && strcmp(answer, top_git) == 0);
    git::repository_t repository = git::open(context, main_root);
    char expected[PATH_MAX];
    _join(expected, sizeof(expected), main_root, ".git");
    CHECK(_same(git::git_directory(context, repository), expected));
    git::close(context, repository);
    unsetenv("GIT_DIR");

    setenv("GIT_WORK_TREE", top, 1);
    const char *toplevel[] = {"rev-parse", "--show-toplevel"};
    CHECK(_git(main_root, toplevel, PYCO_COUNT_OF(toplevel), answer, sizeof(answer)) == 0 && strcmp(answer, top) == 0);
    repository = git::open(context, main_root);
    CHECK(_same(git::root(context, repository), main_root));
    git::close(context, repository);
    unsetenv("GIT_WORK_TREE");

    // the person's command-line configuration: malformed, it fails every plain git
    setenv("GIT_CONFIG_PARAMETERS", "'bogus", 1);
    CHECK(_git(main_root, toplevel, PYCO_COUNT_OF(toplevel)) != 0);
    repository = git::open(context, main_root);
    CHECK(_same(git::root(context, repository), main_root));
    git::close(context, repository);
    unsetenv("GIT_CONFIG_PARAMETERS");

    setenv("GIT_CONFIG_COUNT", "1", 1); // a count with no GIT_CONFIG_KEY_0
    CHECK(_git(main_root, toplevel, PYCO_COUNT_OF(toplevel)) != 0);
    repository = git::open(context, main_root);
    CHECK(_same(git::root(context, repository), main_root));
    git::close(context, repository);
    unsetenv("GIT_CONFIG_COUNT");
}

// ---- status ----

// Records joined as git joins them with -z - each ended by a NUL - into a buffer the parser may own: `length` bytes and
// a zero past them, from g_allocator.
static char *_records(const char *const *records, uint32_t count, uint32_t *length)
{
    *length = 0;
    for (uint32_t index = 0; index < count; index++)
    {
        *length += (uint32_t)strlen(records[index]) + 1;
    }
    char *text = allocate_array<char>(g_allocator, (size_t)*length + 1);
    uint32_t at = 0;
    for (uint32_t index = 0; index < count; index++)
    {
        size_t record = strlen(records[index]);
        memcpy(text + at, records[index], record);
        at += (uint32_t)record;
        text[at++] = 0;
    }
    text[at] = 0;
    return text;
}

// One fixture parsed: -> true when it parsed, `status` then its own; refused, the buffer let go here.
static bool _parse_records(const char *const *records, uint32_t count, uint32_t name_length, git::status_t *status, uint32_t cut = 0)
{
    uint32_t length = 0;
    char *text = _records(records, count, &length);
    char words[256];
    bool parsed = git::_status_parse(g_allocator, text, length - cut, name_length, status, words, sizeof(words));
    if (!parsed)
    {
        free(g_allocator, text, (size_t)length + 1); // allocated whole, whatever was cut from what the parse saw
    }
    return parsed;
}

static bool _text_is(string_t text, const char *expected) { return text.length == strlen(expected) && memcmp(text.data, expected, text.length) == 0; }
// A blob's name: as asked, and the zero after it its header promises (the block unzeroed, so a zero left
// unwritten reads as the tracking allocator's scribble).
static bool _name_is(string_t name, const char *expected) { return _text_is(name, expected) && name.data[name.length] == 0; }

#define H40 "0123456789abcdef0123456789abcdef01234567"
#define H40B "89abcdef0123456789abcdef0123456789abcdef"
#define H64 "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"

static void test_status_rules()
{
    using namespace git;
    // every kind of record, with the branch's headers and one git might add later
    const char *every[] = {
        "# branch.oid " H40,
        "# branch.head main",
        "# branch.upstream origin/main",
        "# branch.ab +3 -1",
        "# stash 2",
        "# branch.future something",
        "1 .M N... 100644 100644 100644 " H40 " " H40 " a file.txt",
        "2 R. N... 100644 100644 100644 " H40 " " H40B " R100 new name.txt",
        "old name.txt",
        "u UU N... 100644 100755 120000 100644 " H40 " " H40B " " H40 " conflict.txt", // three stage modes, each its own
        "1 .M S.MU 160000 160000 160000 " H40 " " H40 " inner",
        "? n\xc3\xa9w\nline.txt",
        "! ignored.o",
    };
    status_t status = {};
    CHECK(_parse_records(every, PYCO_COUNT_OF(every), 40, &status));
    CHECK(_text_is(status.commit, H40) && _text_is(status.branch, "main") && _text_is(status.upstream, "origin/main") && !status.initial && !status.detached);
    CHECK(status.ahead_behind && status.ahead == 3 && status.behind == 1 && status.stashes == 2 && status.entry_count == 6);
    if (status.entry_count == 6)
    {
        const status_entry_t *entries = status.entries;
        CHECK(entries[0].kind == entry_kind_t::changed && entries[0].staged == change_t::unchanged && entries[0].unstaged == change_t::modified && !entries[0].submodule);
        CHECK(entries[0].modes[0] == 0100644 && entries[0].modes[1] == 0100644 && entries[0].mode_worktree == 0100644 && _text_is(entries[0].objects[1], H40) && _text_is(entries[0].path, "a file.txt"));
        CHECK(entries[1].kind == entry_kind_t::renamed && entries[1].staged == change_t::renamed && !entries[1].copied && entries[1].score == 100);
        CHECK(_text_is(entries[1].path, "new name.txt") && _text_is(entries[1].original_path, "old name.txt") && _text_is(entries[1].objects[1], H40B));
        CHECK(entries[2].kind == entry_kind_t::unmerged && entries[2].staged == change_t::unmerged && entries[2].unstaged == change_t::unmerged && entries[2].mode_worktree == 0100644);
        CHECK(entries[2].modes[0] == 0100644 && entries[2].modes[1] == 0100755 && entries[2].modes[2] == 0120000);
        CHECK(_text_is(entries[2].objects[0], H40) && _text_is(entries[2].objects[1], H40B) && _text_is(entries[2].objects[2], H40) && _text_is(entries[2].path, "conflict.txt"));
        CHECK(entries[3].submodule && !entries[3].submodule_commit_changed && entries[3].submodule_tracked_changes && entries[3].submodule_untracked_changes && entries[3].modes[0] == 0160000);
        CHECK(entries[4].kind == entry_kind_t::untracked && entries[4].path.length == 13 && memcmp(entries[4].path.data, "n\xc3\xa9w\nline.txt", 13) == 0);
        CHECK(entries[5].kind == entry_kind_t::ignored && _text_is(entries[5].path, "ignored.o"));
    }
    close(&status);
    CHECK(!status.entries && !status._text);

    // a repository with no commit, HEAD detached, no upstream; a copy; a SHA-256 repository's names
    const char *initial[] = {"# branch.oid (initial)", "# branch.head (detached)", "2 C. N... 100644 100644 100644 " H40 " " H40 " C75 copy.txt", "copy source.txt"};
    CHECK(_parse_records(initial, PYCO_COUNT_OF(initial), 40, &status));
    CHECK(status.initial && status.commit.length == 0 && status.detached && status.branch.length == 0 && !status.ahead_behind && status.entry_count == 1);
    CHECK(status.entry_count == 1 && status.entries[0].copied && status.entries[0].staged == change_t::copied && status.entries[0].score == 75);
    close(&status);
    const char *wide[] = {"# branch.oid " H64, "1 A. N... 000000 100644 100644 " H64 " " H64 " x"};
    CHECK(_parse_records(wide, PYCO_COUNT_OF(wide), 64, &status) && _text_is(status.commit, H64) && status.entries[0].staged == change_t::added && status.entries[0].modes[0] == 0);
    close(&status);
    CHECK(_parse_records(nullptr, 0, 40, &status) && status.entry_count == 0); // no record at all: nothing to say, and nothing refused
    close(&status);

    // refused: each record wrong in one place
    const char *refused[][2] = {
        {"1 .M N... 100644 100644 100644 " H40 " " H40 " x", nullptr},        // asked at 64
        {"1 .Z N... 100644 100644 100644 " H40 " " H40 " x", nullptr},        // no such letter
        {"1 .M X... 100644 100644 100644 " H40 " " H40 " x", nullptr},        // no such submodule field
        {"1 .M SXM. 160000 160000 160000 " H40 " " H40 " x", nullptr},        // a submodule's flag wrong
        {"1 .M N... 10064 100644 100644 " H40 " " H40 " x", nullptr},         // five digits
        {"1 .M N... 100648 100644 100644 " H40 " " H40 " x", nullptr},        // not octal
        {"1 .M N... 100644 100644 100644 " H40 " " H40 " ", nullptr},         // no path
        {"2 R. N... 100644 100644 100644 " H40 " " H40 " R101 x", "y"},       // a score past 100
        {"2 R. N... 100644 100644 100644 " H40 " " H40 " X50 x", "y"},        // neither R nor C
        {"2 R. N... 100644 100644 100644 " H40 " " H40 " R50 x", nullptr},    // no original path
        {"u UU N... 100644 100644 100644 100644 " H40 " " H40 " x", nullptr}, // a stage short
        {"# branch.ab +x -1", nullptr},                                       // no count
        {"# branch.oid " H40B "0", nullptr},                                  // a name too long
        {"3 something", nullptr},                                             // no such record
        {"?", nullptr},                                                       // no path
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(refused); index++)
    {
        uint32_t count = refused[index][1] ? 2 : 1;
        uint32_t name_length = index == 0 ? 64 : 40;
        status = {};
        bool parsed = _parse_records(refused[index], count, name_length, &status);
        CHECK(!parsed && !status.entries);
        if (parsed)
        {
            printf("     refused[%u] parsed\n", index);
            close(&status);
        }
    }
    const char *cut[] = {"1 .M N... 100644 100644 100644 " H40 " " H40 " x"};
    CHECK(!_parse_records(cut, 1, 40, &status, 1)); // its last NUL missing: the output cut short
}

// ---- blobs and entries, the rules ----

static const char _NAME_A[] = "5bc38c7c0d2032d128a4ac8a655f8bc9ead5b475";
static const char _NAME_B[] = "814f4a422927b82f5f8a43f8fab6d3839e3983f2";
static const char _NAME_C[] = "fe0ba73895aef3d075a541d17075fe4f2b3ec1b4";

static bool _header(const char *line, uint32_t name_length, git::_batch_header_t *header) { return git::_batch_header_parse(string(line), name_length, header); }

// An object's name: its length and its digits - the one rule between the app's string and what is written to git.
// cat-file's header: found, missing, and anything else refused.
static void test_blob_rules()
{
    char line[256];
    CHECK(git::_object_name_valid(string(_NAME_A), 40));
    char upper[41];
    snprintf(upper, sizeof(upper), "%s", _NAME_A);
    for (uint32_t index = 0; index < 40; index++)
    {
        upper[index] = upper[index] >= 'a' && upper[index] <= 'f' ? (char)(upper[index] - 'a' + 'A') : upper[index];
    }
    CHECK(git::_object_name_valid(string(upper), 40)); // git takes either case
    CHECK(!git::_object_name_valid(string(_NAME_A), 64) && !git::_object_name_valid({_NAME_A, 39}, 40));
    snprintf(line, sizeof(line), "%s0", _NAME_A);
    CHECK(!git::_object_name_valid(string(line), 40));
    CHECK(!git::_object_name_valid(string("HEAD"), 40) && !git::_object_name_valid(string(""), 40) && !git::_object_name_valid({}, 40));
    snprintf(line, sizeof(line), "%.26s\ncontents HEAD", _NAME_A); // 40 bytes: a second command after a newline
    CHECK(strlen(line) == 40 && !git::_object_name_valid(string(line), 40));
    snprintf(line, sizeof(line), "%.39sg", _NAME_A);
    CHECK(!git::_object_name_valid(string(line), 40));

    git::_batch_header_t header = {};
    snprintf(line, sizeof(line), "%s blob 6", _NAME_A);
    CHECK(_header(line, 40, &header) && !header.missing && _text_is(header.type, "blob") && header.size == 6);
    snprintf(line, sizeof(line), "%s tree 0", _NAME_A);
    CHECK(_header(line, 40, &header) && _text_is(header.type, "tree") && header.size == 0);
    snprintf(line, sizeof(line), "%s commit 118", _NAME_A);
    CHECK(_header(line, 40, &header) && _text_is(header.type, "commit") && header.size == 118);
    snprintf(line, sizeof(line), "%s tag 9999999999999999999", _NAME_A); // nineteen digits: past every bound, and read whole
    CHECK(_header(line, 40, &header) && _text_is(header.type, "tag") && header.size == 9999999999999999999ull);
    snprintf(line, sizeof(line), "%s missing", _NAME_A);
    CHECK(_header(line, 40, &header) && header.missing);
    snprintf(line, sizeof(line), "%s missing", upper); // the name as it was asked
    CHECK(_header(line, 40, &header) && header.missing);
    snprintf(line, sizeof(line), "%s%.24s blob 1", _NAME_A, _NAME_B); // SHA-256's length
    CHECK(_header(line, 64, &header) && header.size == 1);
    CHECK(!_header(line, 40, &header));

    const char *refused[] = {
        "%.39s blob 6",                 // a short name
        "%s blob",                      // no size
        "%s blob 6 7",                  // a field more
        "%s weird 6",                   // a type git has not
        "%s blob -1",                   // not a size
        "%s blob 6x",                   // nor this
        "%s blob 12345678901234567890", // twenty digits
        "%s  blob 6",                   // an empty field
        "%s blob 6 ",                   // nor at the end
        "%s ambiguous",                 // never asked of a full name
        "%s",                           // nothing after the name
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(refused); index++)
    {
        snprintf(line, sizeof(line), refused[index], _NAME_A);
        CHECK(!_header(line, 40, &header));
    }
    snprintf(line, sizeof(line), "%s blob 6", upper); // git names what it found in lower case
    CHECK(!_header(line, 40, &header));
    CHECK(!_header("", 40, &header));
}

// Up to three of ls-tree's or ls-files' records - null ends them - parsed for `path`: -> true when it parsed, `entry`
// then its own; refused, the buffer let go here.
static bool _parse_entry(const char *path, bool index, git::entry_t *entry, const char *first, const char *second = nullptr, const char *third = nullptr, uint32_t cut = 0)
{
    const char *records[3] = {first, second, third};
    uint32_t count = 0;
    while (count < 3 && records[count])
    {
        count++;
    }
    uint32_t length = 0;
    char *text = _records(records, count, &length);
    char words[256];
    bool parsed = git::_entry_parse(g_allocator, text, length - cut, 40, string(path), index, entry, words, sizeof(words));
    if (!parsed)
    {
        free(g_allocator, text, (size_t)length + 1);
    }
    return parsed;
}

// ls-tree's and ls-files' records, kept to the path asked: a file, a directory's own record but never its children,
// a submodule's commit, the index's stages, nothing at all - and records git never writes refused.
static void test_entry_rules()
{
    char records[6][160];
    git::entry_t entry = {};
    snprintf(records[0], sizeof(records[0]), "100644 blob %s\tfile.txt", _NAME_A);
    CHECK(_parse_entry("file.txt", false, &entry, records[0]) && !entry.missing && !entry.conflicted && entry.modes[0] == 0100644 && _text_is(entry.objects[0], _NAME_A));
    git::close(&entry);
    CHECK(_parse_entry("file", false, &entry, records[0]) && entry.missing); // a prefix is not the path
    git::close(&entry);
    snprintf(records[0], sizeof(records[0]), "040000 tree %s\td", _NAME_A);
    CHECK(_parse_entry("d", false, &entry, records[0]) && entry.modes[0] == 040000);
    git::close(&entry);
    snprintf(records[0], sizeof(records[0]), "100644 blob %s\td/a", _NAME_A);
    snprintf(records[1], sizeof(records[1]), "100755 blob %s\td/b c", _NAME_B);
    CHECK(_parse_entry("d", false, &entry, records[0], records[1]) && entry.missing); // children, not it
    git::close(&entry);
    CHECK(_parse_entry("d/b c", false, &entry, records[0], records[1]) && entry.modes[0] == 0100755 && _text_is(entry.objects[0], _NAME_B));
    git::close(&entry);
    snprintf(records[0], sizeof(records[0]), "160000 commit %s\tinner", _NAME_C);
    CHECK(_parse_entry("inner", false, &entry, records[0]) && entry.modes[0] == 0160000 && _text_is(entry.objects[0], _NAME_C));
    git::close(&entry);
    CHECK(_parse_entry("file.txt", false, &entry, nullptr) && entry.missing);
    git::close(&entry);

    // the index: stage 0, a conflict's three stages and one without its base
    snprintf(records[0], sizeof(records[0]), "100644 %s 0\tfile.txt", _NAME_A);
    CHECK(_parse_entry("file.txt", true, &entry, records[0]) && !entry.conflicted && entry.modes[0] == 0100644 && _text_is(entry.objects[0], _NAME_A));
    git::close(&entry);
    snprintf(records[0], sizeof(records[0]), "100644 %s 1\tfile.txt", _NAME_A);
    snprintf(records[1], sizeof(records[1]), "100644 %s 2\tfile.txt", _NAME_B);
    snprintf(records[2], sizeof(records[2]), "100755 %s 3\tfile.txt", _NAME_C);
    CHECK(_parse_entry("file.txt", true, &entry, records[0], records[1], records[2]) && entry.conflicted && entry.modes[0] == 0100644 && entry.modes[1] == 0100644 && entry.modes[2] == 0100755 &&
          _text_is(entry.objects[0], _NAME_A) && _text_is(entry.objects[1], _NAME_B) && _text_is(entry.objects[2], _NAME_C));
    git::close(&entry);
    CHECK(_parse_entry("file.txt", true, &entry, records[1], records[2]) && entry.conflicted && entry.modes[0] == 0 && entry.objects[0].length == 0 && entry.modes[2] == 0100755);
    git::close(&entry);
    snprintf(records[3], sizeof(records[3]), "100644 %s 0\tdir/deep.txt", _NAME_A);
    CHECK(_parse_entry("dir", true, &entry, records[3]) && entry.missing); // the index holds files
    git::close(&entry);

    // refused: a field short, a mode, a stage, a type, a name; a path twice; stage 0 beside a conflict; cut short
    const char *wrong[] = {"100644 blob\tfile.txt", "10064 blob %s\tfile.txt", "100644 blob %s file.txt", "100648 blob %s\tfile.txt", "100644 blob %s\t"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(wrong); index++)
    {
        snprintf(records[4], sizeof(records[4]), wrong[index], _NAME_A);
        CHECK(!_parse_entry("file.txt", false, &entry, records[4]));
    }
    snprintf(records[4], sizeof(records[4]), "100644 link %s\tfile.txt", _NAME_A);
    CHECK(!_parse_entry("file.txt", false, &entry, records[4]));
    snprintf(records[4], sizeof(records[4]), "100644 blob %.39s\tfile.txt", _NAME_A);
    CHECK(!_parse_entry("file.txt", false, &entry, records[4]));
    snprintf(records[4], sizeof(records[4]), "100644 %s 4\tfile.txt", _NAME_A);
    CHECK(!_parse_entry("file.txt", true, &entry, records[4]));
    snprintf(records[4], sizeof(records[4]), "100644 %s 0\tfile.txt", _NAME_A);
    CHECK(!_parse_entry("file.txt", true, &entry, records[4], records[4]));
    CHECK(!_parse_entry("file.txt", true, &entry, records[4], records[1]));
    CHECK(!_parse_entry("file.txt", true, &entry, records[1], records[4]));
    snprintf(records[0], sizeof(records[0]), "100644 blob %s\tfile.txt", _NAME_A);
    CHECK(!_parse_entry("file.txt", false, &entry, records[0], records[0]));
    CHECK(!_parse_entry("file.txt", false, &entry, records[0], nullptr, nullptr, 1));
}

// ---- changes, the rules ----

// Up to four records of a raw diff - null ends them, each NUL-ended as -z ends it - parsed: -> true when they parsed,
// `changes` then their own; refused, the buffer let go here.
static bool _parse_changes(git::changes_t *changes, uint32_t name_length, const char *a, const char *b = nullptr, const char *c = nullptr, const char *d = nullptr, uint32_t cut = 0)
{
    const char *records[4] = {a, b, c, d};
    uint32_t count = 0;
    while (count < 4 && records[count])
    {
        count++;
    }
    uint32_t length = 0;
    char *text = _records(records, count, &length);
    char words[256];
    bool parsed = git::_changes_parse(g_allocator, text, length - cut, name_length, changes, words, sizeof(words));
    if (!parsed)
    {
        free(g_allocator, text, (size_t)length + 1);
    }
    return parsed;
}

// A raw diff's records: each letter, a side the path is not on as 0 and empty, a rename's two paths and its score,
// paths with a space and a newline, SHA-256's names - and records wrong in one place each refused.
static void test_changes_rules()
{
    using git::change_t;
    git::changes_t changes = {};
    char header[6][192];
    snprintf(header[0], sizeof(header[0]), ":100644 100644 %s %s M", H40, H40B);
    snprintf(header[1], sizeof(header[1]), ":000000 100644 %s %s A", "0000000000000000000000000000000000000000", H40B);
    snprintf(header[2], sizeof(header[2]), ":100644 000000 %s %s D", H40, "0000000000000000000000000000000000000000");
    snprintf(header[3], sizeof(header[3]), ":100644 100644 %s %s R098", H40, H40B);
    CHECK(_parse_changes(&changes, 40, header[0], "file.txt") && changes.entry_count == 1 && changes.entries[0].change == change_t::modified && changes.entries[0].modes[0] == 0100644 && changes.entries[0].modes[1] == 0100644 &&
          _text_is(changes.entries[0].objects[0], H40) && _text_is(changes.entries[0].objects[1], H40B) && _text_is(changes.entries[0].path, "file.txt") && changes.entries[0].original_path.length == 0);
    git::close(&changes);
    CHECK(_parse_changes(&changes, 40, header[1], "new file.txt", header[2], "gone\nline.txt") && changes.entry_count == 2);
    CHECK(changes.entry_count == 2 && changes.entries[0].change == change_t::added && changes.entries[0].modes[0] == 0 && changes.entries[0].objects[0].length == 0 && _text_is(changes.entries[0].path, "new file.txt"));
    CHECK(changes.entry_count == 2 && changes.entries[1].change == change_t::deleted && changes.entries[1].modes[1] == 0 && changes.entries[1].objects[1].length == 0 && _text_is(changes.entries[1].path, "gone\nline.txt"));
    git::close(&changes);
    CHECK(_parse_changes(&changes, 40, header[3], "from.txt", "to.txt") && changes.entry_count == 1 && changes.entries[0].change == change_t::renamed && changes.entries[0].score == 98 &&
          _text_is(changes.entries[0].original_path, "from.txt") && _text_is(changes.entries[0].path, "to.txt"));
    git::close(&changes);
    const char *letters[] = {"T", "U", "C100"};
    const change_t kinds[] = {change_t::type_changed, change_t::unmerged, change_t::copied};
    for (uint32_t index = 0; index < 3; index++)
    {
        snprintf(header[4], sizeof(header[4]), ":100644 120000 %s %s %s", H40, H40B, letters[index]);
        bool paired = kinds[index] == change_t::copied;
        CHECK(_parse_changes(&changes, 40, header[4], "one.txt", paired ? "two.txt" : nullptr) && changes.entries[0].change == kinds[index] && changes.entries[0].modes[1] == 0120000);
        git::close(&changes);
    }
    CHECK(_parse_changes(&changes, 40, nullptr) && changes.entry_count == 0); // nothing differs
    git::close(&changes);
    snprintf(header[5], sizeof(header[5]), ":100644 100644 %s %s M", H64, H64);
    CHECK(_parse_changes(&changes, 64, header[5], "wide.txt") && changes.entries[0].objects[1].length == 64);
    git::close(&changes);
    CHECK(!_parse_changes(&changes, 40, header[5], "wide.txt")); // 64 digits where 40 are the repository's

    const char *wrong[] = {
        "100644 100644 %s %s M",     // no colon
        ":100644 100644 %s M",       // a name short
        ":10064 100644 %s %s M",     // a mode
        ":100644 100648 %s %s M",    // nor this
        ":100644 100644 %s %s X",    // a letter git uses for a bug
        ":100644 100644 %s %s",      // no letter
        ":100644 100644 %s %s M90",  // a score only a rename carries
        ":100644 100644 %s %s R",    // a rename without one
        ":100644 100644 %s %s R101", // past 100
        ":100644 100644 %s %s  M",   // an empty field
        ":100644 100644 %s %.39s M", // a short name
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(wrong); index++)
    {
        snprintf(header[4], sizeof(header[4]), wrong[index], H40, H40B);
        CHECK(!_parse_changes(&changes, 40, header[4], "file.txt"));
    }
    CHECK(!_parse_changes(&changes, 40, header[3], "from.txt"));                      // a rename's second path missing
    CHECK(!_parse_changes(&changes, 40, header[0], ""));                              // an empty path
    CHECK(!_parse_changes(&changes, 40, header[0], "file.txt", nullptr, nullptr, 1)); // cut short
}

// ---- blame, the rules ----

// blame --incremental's lines, each ended by a newline, from the suite's own: Bob's commit with every tag, a later entry
// citing it by name alone, the first commit with a quoted path and tags to skip, and the contents' own line.
static const char *const _BLAME_LINES[] = {
    H40 " 2 2 1",
    "author Bob",
    "author-mail <bob@example.com>",
    "author-time 1009843200",
    "author-tz +0100",
    "committer Bob",
    "committer-mail <bob@example.com>",
    "committer-time 1009846800",
    "committer-tz -0530",
    "summary second",
    "previous " H40B " f.txt",
    "filename g.txt",
    H40B " 1 1 2",
    "author Ann",
    "author-mail <ann@example.com>",
    "author-time 978307200",
    "author-tz +0000",
    "committer Ann",
    "committer-mail <ann@example.com>",
    "committer-time 978307200",
    "committer-tz +0000",
    "summary first",
    "boundary",
    "ignored",
    "a-tag-git-adds-later with a value",
    "filename \"n\\303\\251w\\nline.txt\"",
    H40 " 4 4 1",
    "previous " H40B " f.txt",
    "filename g.txt",
    "0000000000000000000000000000000000000000 3 3 1",
    "author External file (--contents)",
    "author-mail <external.file>",
    "author-time 1793303136",
    "author-tz +0100",
    "committer External file (--contents)",
    "committer-mail <external.file>",
    "committer-time 1793303136",
    "committer-tz +0100",
    "summary Version of g.txt from standard input",
    "filename g.txt",
};

// The lines joined, each with its newline, into `text`: -> the length.
static uint32_t _blame_text(const char *const *lines, uint32_t count, char *text, size_t capacity)
{
    size_t at = 0;
    for (uint32_t index = 0; index < count; index++)
    {
        at += (size_t)snprintf(text + at, capacity - at, "%s\n", lines[index]);
    }
    return (uint32_t)at;
}

// One text read whole - or a byte at a time, as a pipe might bring it - and taken as one part: -> true when it read.
static bool _blame_whole(const char *text, uint32_t length, git::blame_t *blame, bool bytewise = false)
{
    git::_blame_reader_t reader = {};
    git::_blame_reader_init(&reader, g_allocator, 40);
    char words[256];
    bool read = true;
    for (uint32_t end = bytewise ? 0 : length; read && end <= length; end++)
    {
        read = git::_blame_read(&reader, text, end, words, sizeof(words));
    }
    read = read && !reader.in_entry && reader.at == length && git::_blame_part(&reader, text, g_allocator, blame, words, sizeof(words));
    git::_blame_reader_free(&reader);
    return read;
}

// blame --incremental read: every tag of a commit, the same commit cited again by its name alone, a quoted path
// unquoted, tags git may add skipped, the null name as the contents' own lines with no author - whole, and a byte at
// a time; parts each whole by themselves; and lines git never writes refused.
static void test_blame_rules()
{
    char text[4096];
    uint32_t length = _blame_text(_BLAME_LINES, PYCO_COUNT_OF(_BLAME_LINES), text, sizeof(text));
    for (uint32_t bytewise = 0; bytewise < 2; bytewise++)
    {
        git::blame_t blame = {};
        CHECK(_blame_whole(text, length, &blame, bytewise == 1) && blame.range_count == 4 && blame.commit_count == 3);
        if (blame.range_count != 4 || blame.commit_count != 3)
        {
            git::close(&blame);
            continue;
        }
        const git::blame_range_t *ranges = blame.ranges;
        const git::blame_commit_t &bob = blame.commits[ranges[0].commit];
        CHECK(ranges[0].line == 1 && ranges[0].source_line == 1 && ranges[0].count == 1 && _text_is(ranges[0].path, "g.txt") && _text_is(ranges[0].previous, H40B) && _text_is(ranges[0].previous_path, "f.txt"));
        CHECK(_text_is(bob.object_name, H40) && !bob.uncommitted && _text_is(bob.author, "Bob") && _text_is(bob.author_mail, "<bob@example.com>") && bob.author_time == 1009843200 && bob.author_zone == 60);
        CHECK(_text_is(bob.committer, "Bob") && bob.committer_time == 1009846800 && bob.committer_zone == -330 && _text_is(bob.summary, "second"));
        const char odd[] = "n\xc3\xa9w\nline.txt";
        CHECK(ranges[1].line == 0 && ranges[1].count == 2 && _text_is(blame.commits[ranges[1].commit].author, "Ann") && ranges[1].path.length == sizeof(odd) - 1 && memcmp(ranges[1].path.data, odd, sizeof(odd) - 1) == 0 && ranges[1].previous.length == 0);
        CHECK(ranges[2].line == 3 && ranges[2].commit == ranges[0].commit); // cited by name alone: the same commit
        const git::blame_commit_t &own = blame.commits[ranges[3].commit];
        CHECK(ranges[3].line == 2 && own.uncommitted && own.object_name.length == 40 && own.author.length == 0 && own.summary.length == 0 && own.author_time == 0);
        git::close(&blame);
    }

    // parts: the first entry alone, then the rest - Bob's commit in each that cites it, described in each
    git::_blame_reader_t reader = {};
    git::_blame_reader_init(&reader, g_allocator, 40);
    char words[256];
    char head[4096];
    uint32_t first = _blame_text(_BLAME_LINES, 12, head, sizeof(head)); // through Bob's entry's filename: the length alone, from a buffer of its own
    git::blame_t part = {};
    CHECK(git::_blame_read(&reader, text, first, words, sizeof(words)) && git::_blame_part(&reader, text, g_allocator, &part, words, sizeof(words)) && part.range_count == 1 && part.commit_count == 1);
    git::close(&part);
    CHECK(git::_blame_part(&reader, text, g_allocator, &part, words, sizeof(words)) && part.range_count == 0 && part.commit_count == 0); // nothing new
    git::close(&part);
    CHECK(git::_blame_read(&reader, text, length, words, sizeof(words)) && git::_blame_part(&reader, text, g_allocator, &part, words, sizeof(words)) && part.range_count == 3 && part.commit_count == 3);
    bool described = part.range_count == 3;
    for (uint32_t index = 0; described && index < part.range_count; index++)
    {
        const git::blame_commit_t &commit = part.commits[part.ranges[index].commit];
        described = commit.object_name.length == 40 && (commit.uncommitted || commit.author.length > 0);
    }
    CHECK(described); // Bob's commit, cited again, described again in this part
    git::close(&part);
    git::_blame_reader_free(&reader);

    // refused: a short name, a count or a line of 0, a tag before any header, a commit never described, a file of no
    // name, a time and a zone git never writes, a previous of a short name; a path quoted as git never quotes
    char wrong[6][256];
    snprintf(wrong[0], sizeof(wrong[0]), "%.39s 1 1 1\n", H40);
    snprintf(wrong[1], sizeof(wrong[1]), "%s 1 1 0\n", H40);
    snprintf(wrong[2], sizeof(wrong[2]), "%s 1 0 1\n", H40);
    snprintf(wrong[3], sizeof(wrong[3]), "author Bob\n");
    snprintf(wrong[4], sizeof(wrong[4]), "%s 1 1 1\nfilename g.txt\n", H40);
    snprintf(wrong[5], sizeof(wrong[5]), "%s 1 1 1\nauthor Bob\nfilename \n", H40);
    for (uint32_t index = 0; index < PYCO_COUNT_OF(wrong); index++)
    {
        git::blame_t blame = {};
        CHECK(!_blame_whole(wrong[index], (uint32_t)strlen(wrong[index]), &blame));
    }
    snprintf(wrong[0], sizeof(wrong[0]), "%s 1 1 1\nauthor Bob\nprevious 0123 f.txt\nfilename g.txt\n", H40);
    git::blame_t refused = {};
    CHECK(!_blame_whole(wrong[0], (uint32_t)strlen(wrong[0]), &refused));
    // **A stranger's date is unknown, never a failure** (history's reader, 2b): what blame prints for one git cannot read
    // (time 0, zone "(unknown)"), a time past int64 (git's 18446744073709551615), a zone past +14:00, a time that is no
    // number, a zone too short, one past 59 minutes, a date never printed - each read with its bit, time and zone 0, the
    // other date whole; "-0000" read as UTC, no bit.
    struct
    {
        const char *dates;
        uint32_t unread;
    } const stranger[] = {
        {"author-time 0\nauthor-tz (unknown)\ncommitter-time 5\ncommitter-tz +0200", git::LOG_UNREAD_AUTHOR_DATE},
        {"author-time 5\nauthor-tz +0200\ncommitter-time 18446744073709551615\ncommitter-tz +0100", git::LOG_UNREAD_COMMITTER_DATE},
        {"author-time 1700000400\nauthor-tz +1500\ncommitter-time 5\ncommitter-tz +0200", git::LOG_UNREAD_AUTHOR_DATE},
        {"author-time 12x\nauthor-tz +0100\ncommitter-time 5\ncommitter-tz +0200", git::LOG_UNREAD_AUTHOR_DATE},
        {"author-time 5\nauthor-tz +0200\ncommitter-time 5\ncommitter-tz +01", git::LOG_UNREAD_COMMITTER_DATE},
        {"author-time 5\nauthor-tz +0200\ncommitter-time 5\ncommitter-tz +0160", git::LOG_UNREAD_COMMITTER_DATE},
        {"author-time 5\nauthor-tz +0200", git::LOG_UNREAD_COMMITTER_DATE},
        {"author-time 5\nauthor-tz +0200\ncommitter-time 5\ncommitter-tz -0000", 0},
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(stranger); index++)
    {
        char entry[512];
        snprintf(entry, sizeof(entry), "%s 1 1 1\nauthor Bob\n%s\nsummary s\nfilename g.txt\n", H40, stranger[index].dates);
        git::blame_t dated = {};
        CHECK(_blame_whole(entry, (uint32_t)strlen(entry), &dated, index % 2 == 1) && dated.commit_count == 1);
        if (dated.commit_count == 1)
        {
            const git::blame_commit_t &commit = dated.commits[0];
            bool author_unread = stranger[index].unread & git::LOG_UNREAD_AUTHOR_DATE;
            bool committer_unread = stranger[index].unread & git::LOG_UNREAD_COMMITTER_DATE;
            CHECK(commit.unread == stranger[index].unread && _text_is(commit.summary, "s"));
            CHECK(author_unread ? (commit.author_time == 0 && commit.author_zone == 0) : (commit.author_time == 5 && commit.author_zone == 120));
            CHECK(committer_unread ? (commit.committer_time == 0 && commit.committer_zone == 0) : (commit.committer_time == 5 && commit.committer_zone == (index == 7 ? 0 : 120)));
        }
        git::close(&dated);
    }
    snprintf(wrong[0], sizeof(wrong[0]), "%s 1 1 1\nauthor Bob\nfilename \"unended\n", H40);
    git::blame_t blame = {};
    CHECK(!_blame_whole(wrong[0], (uint32_t)strlen(wrong[0]), &blame));
    // an entry not ended: read as far as it goes, and not whole
    git::_blame_reader_init(&reader, g_allocator, 40);
    snprintf(wrong[0], sizeof(wrong[0]), "%s 1 1 1\nauthor Bob\n", H40);
    CHECK(git::_blame_read(&reader, wrong[0], (uint32_t)strlen(wrong[0]), words, sizeof(words)) && reader.in_entry);
    git::_blame_reader_free(&reader);
}

// ---- log, refs and worktrees, the rules ----

// Fields joined with a NUL after each - as -z ends log's commits, and worktree list's fields - into `text`: -> the
// length. A null field ends a worktree's record with an empty one.
static uint32_t _nul_fields(const char *const *fields, uint32_t count, char *text, size_t capacity)
{
    size_t at = 0;
    for (uint32_t index = 0; index < count; index++)
    {
        size_t length = fields[index] ? strlen(fields[index]) : 0;
        if (at + length + 1 > capacity)
        {
            break;
        }
        memcpy(text + at, fields[index] ? fields[index] : "", length);
        at += length;
        text[at++] = 0;
    }
    return (uint32_t)at;
}

// A log's bytes read as they come - in `chunk`s (0: whole), onto held bytes the reader cuts as it reads - and taken
// as one part: -> true when it read and nothing was left half read.
static bool _log_chunked(const char *text, size_t length, git::log_t *log, size_t chunk, bool bodies = true)
{
    git::_log_reader_t reader = {};
    git::_log_reader_init(&reader, g_allocator, 40, bodies);
    list_t<char> held = {};
    list_init(&held, g_allocator);
    char words[256];
    bool read = true;
    size_t step = chunk ? chunk : length;
    for (size_t at = 0; read && at < length; at += step)
    {
        size_t count = minimum(step, length - at);
        read = list_reserve(&held, held.length + (uint32_t)count);
        if (read)
        {
            memcpy(held.data + held.length, text + at, count);
            held.length += (uint32_t)count;
            read = git::_log_read(&reader, &held, words, sizeof(words));
        }
    }
    read = read && reader.at == held.length && git::_log_part(&reader, &held, g_allocator, 0, log);
    read = read && held.length == 0; // every record given, their bytes let go
    list_free(&held);
    git::_log_reader_free(&reader);
    return read;
}

// ... whole, or a byte at a time.
static bool _log_whole(const char *text, uint32_t length, git::log_t *log, bool bytewise = false) { return _log_chunked(text, length, log, bytewise ? 1 : 0); }

// One record's fields onto `out` at `at`, each ended by a NUL: -> the new end. `out` holds them (sized by the caller).
static size_t _log_record_onto(char *out, size_t at, const char *const *fields, const size_t *lengths, uint32_t count)
{
    for (uint32_t index = 0; index < count; index++)
    {
        memcpy(out + at, fields[index], lengths[index]);
        at += lengths[index];
        out[at++] = 0;
    }
    return at;
}

// **Every stranger's field cut and counted** (history's reader, part 1), read whole and in chunks of 7 and 4093
// bytes: an author of 1 MiB, a mail of 300 bytes, a subject of "x" and 1000 "é" (each cap mid-sequence), a body of
// 2 MiB and a hundred parents - each kept to its bound, its bit set, the subject's and body's whole lengths said - and
// the plain commit after it read whole. A cut that would split a sequence lets go of its lead too; bytes that are no
// UTF-8 are cut where they are. A name past the repository's length is refused, cut or not. Without bodies, nine fields
// a commit. And parts: the first `most` given, the rest - and a record half come - moved down and read on.
static void _log_cut_rules()
{
    const size_t AUTHOR = 1u << 20;
    const size_t BODY = 2u << 20;
    const size_t SUBJECT = 1 + 1000 * 2;
    const size_t PARENTS = 100 * 41 - 1;
    const size_t capacity = AUTHOR + BODY + SUBJECT + PARENTS + 4096;
    char *big = allocate_array<char>(g_allocator, capacity);
    char *author = allocate_array<char>(g_allocator, AUTHOR);
    char *body = allocate_array<char>(g_allocator, BODY);
    char subject[SUBJECT];
    char parents[PARENTS];
    char mail[300];
    memset(author, 'a', AUTHOR);
    memset(body, 'b', BODY);
    memset(mail, 'm', sizeof(mail));
    subject[0] = 'x';
    for (uint32_t pair = 0; pair < 1000; pair++)
    {
        subject[1 + pair * 2] = (char)0xc3;
        subject[2 + pair * 2] = (char)0xa9;
    }
    for (uint32_t parent = 0; parent < 100; parent++)
    {
        memcpy(parents + parent * 41, parent % 2 ? H40B : H40, 40);
        if (parent < 99)
        {
            parents[parent * 41 + 40] = ' ';
        }
    }
    const char *const fields[] = {H40, parents, author, mail, "1 1 +0000", "C", "c@x", "2 2 +0000", subject, body};
    const size_t lengths[] = {40, PARENTS, AUTHOR, sizeof(mail), 9, 1, 3, 9, SUBJECT, BODY};
    const char *const plain[] = {H40B, H40, "Bob", "b@x", "3 3 +0000", "Bob", "b@x", "4 4 +0000", "plain", "its body\n"};
    const size_t plain_lengths[] = {40, 40, 3, 3, 9, 3, 3, 9, 5, 9};
    size_t length = _log_record_onto(big, 0, fields, lengths, 10);
    length = _log_record_onto(big, length, plain, plain_lengths, 10);
    const size_t chunks[] = {0, 7, 4093};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(chunks); index++)
    {
        git::log_t log = {};
        CHECK(_log_chunked(big, length, &log, chunks[index]) && log.commit_count == 2);
        if (log.commit_count == 2)
        {
            const git::log_commit_t &cut = log.commits[0];
            CHECK(cut.parent_count == git::LOG_PARENTS_MAXIMUM && _text_is(cut.parents[63], H40B) && cut.author.length == git::LOG_NAME_BYTES && cut.author_mail.length == git::LOG_NAME_BYTES);
            CHECK(cut.cut == (git::LOG_CUT_PARENTS | git::LOG_CUT_AUTHOR | git::LOG_CUT_AUTHOR_MAIL | git::LOG_CUT_SUBJECT | git::LOG_CUT_BODY));
            CHECK(cut.subject.length == 1023 && cut.subject_bytes == SUBJECT && (uint8_t)cut.subject.data[1022] == 0xa9); // "x" and 511 whole "é"
            CHECK(cut.body.length == git::LOG_BODY_BYTES && cut.body_bytes == BODY && _text_is(cut.committer, "C") && cut.committer_time == 2);
            const git::log_commit_t &after = log.commits[1];
            CHECK(after.cut == 0 && _text_is(after.subject, "plain") && after.subject_bytes == 5 && _text_is(after.body, "its body\n") && after.body_bytes == 9 && after.parent_count == 1);
        }
        git::close(&log);
    }
    // a three-byte sequence cut after its lead and one continuation: both let go; bytes that are no UTF-8 cut where they are
    char euros[2 + 400 * 3];
    euros[0] = 'a';
    euros[1] = 'b';
    for (uint32_t euro = 0; euro < 400; euro++)
    {
        memcpy(euros + 2 + euro * 3, "\xe2\x82\xac", 3);
    }
    char strays[2000];
    memset(strays, 0x80, sizeof(strays));
    const char *const subjects[] = {euros, strays};
    const size_t subject_lengths[] = {sizeof(euros), sizeof(strays)};
    const size_t subject_kept[] = {2 + 340 * 3, git::LOG_SUBJECT_BYTES};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(subjects); index++)
    {
        const char *const record[] = {H40, "", "A", "a@x", "1 1 +0000", "A", "a@x", "1 1 +0000", subjects[index], ""};
        const size_t record_lengths[] = {40, 0, 1, 3, 9, 1, 3, 9, subject_lengths[index], 0};
        length = _log_record_onto(big, 0, record, record_lengths, 10);
        git::log_t log = {};
        CHECK(_log_chunked(big, length, &log, 0) && log.commit_count == 1 && log.commits[0].subject.length == subject_kept[index] && log.commits[0].cut == git::LOG_CUT_SUBJECT);
        git::close(&log);
    }
    // a name a digit long, and one of 200 bytes, cut: neither this log's
    char long_name[200];
    memset(long_name, 'a', sizeof(long_name));
    const char *const names[] = {H40 "0", long_name};
    const size_t name_lengths[] = {41, sizeof(long_name)};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(names); index++)
    {
        const char *const record[] = {names[index], "", "A", "a@x", "1 1 +0000", "A", "a@x", "1 1 +0000", "s", ""};
        const size_t record_lengths[] = {name_lengths[index], 0, 1, 3, 9, 1, 3, 9, 1, 0};
        length = _log_record_onto(big, 0, record, record_lengths, 10);
        git::log_t log = {};
        CHECK(!_log_chunked(big, length, &log, 0));
        git::close(&log);
    }
    // without bodies: nine fields a commit, the body empty and its length 0
    const char *const subjects_only[] = {H40, "", "A", "a@x", "1 1 +0000", "A", "a@x", "1 1 +0000", "first", H40B, H40, "B", "b@x", "2 2 +0000", "B", "b@x", "2 2 +0000", "second"};
    const size_t subjects_only_lengths[] = {40, 0, 1, 3, 9, 1, 3, 9, 5, 40, 40, 1, 3, 9, 1, 3, 9, 6};
    length = _log_record_onto(big, 0, subjects_only, subjects_only_lengths, PYCO_COUNT_OF(subjects_only));
    for (uint32_t chunk = 0; chunk < 2; chunk++)
    {
        git::log_t log = {};
        CHECK(_log_chunked(big, length, &log, chunk, false) && log.commit_count == 2);
        if (log.commit_count == 2)
        {
            CHECK(_text_is(log.commits[0].subject, "first") && log.commits[0].body.length == 0 && log.commits[0].body_bytes == 0 && _text_is(log.commits[1].subject, "second") && log.commits[1].parent_count == 1);
        }
        git::close(&log);
    }
    // parts: three records and half of a fourth; the first two given, then the third, then the fourth once it has come
    const char *const four[] = {"one", "two", "three", "four"};
    const char *const hexes[] = {H40, H40B, H40, H40B};
    length = 0;
    size_t fourth = 0;
    for (uint32_t index = 0; index < 4; index++)
    {
        fourth = index == 3 ? length : fourth;
        const char *const record[] = {hexes[index], "", "A", "a@x", "1 1 +0000", "A", "a@x", "1 1 +0000", four[index], "b"};
        const size_t record_lengths[] = {40, 0, 1, 3, 9, 1, 3, 9, strlen(four[index]), 1};
        length = _log_record_onto(big, length, record, record_lengths, 10);
    }
    git::_log_reader_t reader = {};
    git::_log_reader_init(&reader, g_allocator, 40);
    list_t<char> held = {};
    list_init(&held, g_allocator);
    char words[256];
    size_t half = fourth + 60; // inside the fourth record's fields
    CHECK(list_reserve(&held, (uint32_t)length));
    memcpy(held.data, big, half);
    held.length = (uint32_t)half;
    CHECK(git::_log_read(&reader, &held, words, sizeof(words)) && reader.records.length == 3);
    git::log_t first = {};
    git::log_t second = {};
    git::log_t third = {};
    CHECK(git::_log_part(&reader, &held, g_allocator, 2, &first) && first.commit_count == 2 && reader.records.length == 1);
    CHECK(git::_log_part(&reader, &held, g_allocator, 2, &second) && second.commit_count == 1 && _text_is(second.commits[0].subject, "three") && held.length == half - fourth);
    memcpy(held.data + held.length, big + half, length - half);
    held.length += (uint32_t)(length - half);
    CHECK(git::_log_read(&reader, &held, words, sizeof(words)) && git::_log_part(&reader, &held, g_allocator, 0, &third) && third.commit_count == 1 && held.length == 0);
    CHECK(first.commit_count == 2 && _text_is(first.commits[1].subject, "two") && third.commit_count == 1 && _text_is(third.commits[0].subject, "four") && _text_is(third.commits[0].object_name, H40B) && _text_is(third.commits[0].body, "b"));
    git::close(&first);
    git::close(&second);
    git::close(&third);
    list_free(&held);
    git::_log_reader_free(&reader);
    free(g_allocator, body, BODY);
    free(g_allocator, author, AUTHOR);
    free(g_allocator, big, capacity);
}

// log -z with the library's format: a merge's two parents, a commit with a body of two lines, a root with none -
// whole and a byte at a time - and commits git never writes refused.
static void test_log_rules()
{
    const char *const fields[] = {
        H40,
        H40B " " H40,
        "Ann",
        "ann@example.com",
        "1041379200 1041379200 +0100",
        "Cee",
        "cee@example.com",
        "1041379300 1041379300 -0530",
        "merge side",
        "",
        H40B,
        H40,
        "Bob",
        "bob@example.com",
        "1009843200 1009843200 +0000",
        "Bob",
        "bob@example.com",
        "1009843200 1009843200 +0000",
        "second",
        "body one\nbody two\n",
        H64,
        "",
        "Ann",
        "ann@example.com",
        "978307200 978307200 +0000",
        "Ann",
        "ann@example.com",
        "978307200 978307200 +0000",
        "first",
        "",
    };
    char text[2048];
    uint32_t length = _nul_fields(fields, PYCO_COUNT_OF(fields), text, sizeof(text));
    for (uint32_t bytewise = 0; bytewise < 2; bytewise++)
    {
        git::log_t log = {};
        // the third commit's name is 64 digits, which a repository of 40 refuses: read only the first two here
        uint32_t two = _nul_fields(fields, 20, text, sizeof(text));
        CHECK(_log_whole(text, two, &log, bytewise == 1) && log.commit_count == 2);
        if (log.commit_count == 2)
        {
            const git::log_commit_t &merge = log.commits[0];
            CHECK(_text_is(merge.object_name, H40) && merge.parent_count == 2 && _text_is(merge.parents[0], H40B) && merge.parents[1].length == 40 && _text_is(merge.subject, "merge side") && merge.body.length == 0);
            CHECK(_text_is(merge.author, "Ann") && _text_is(merge.author_mail, "ann@example.com") && merge.author_time == 1041379200 && _text_is(merge.committer, "Cee") && merge.committer_time == 1041379300);
            CHECK(merge.author_zone == 60 && merge.committer_zone == -330 && merge.cut == 0);
            const git::log_commit_t &second = log.commits[1];
            CHECK(second.parent_count == 1 && _text_is(second.parents[0], H40) && _text_is(second.body, "body one\nbody two\n") && second.author_time == 1009843200);
        }
        git::close(&log);
    }
    PYCO_UNUSED(length);
    // a root: no parents
    const char *const root[] = {H40, "", "Ann", "a@x", "1 1 +0000", "Ann", "a@x", "1 1 +0000", "first", ""};
    length = _nul_fields(root, PYCO_COUNT_OF(root), text, sizeof(text));
    git::log_t log = {};
    CHECK(_log_whole(text, length, &log) && log.commit_count == 1 && log.commits[0].parent_count == 0);
    git::close(&log);
    // not whole: nine fields read, the tenth not come - nothing yet
    git::_log_reader_t reader = {};
    git::_log_reader_init(&reader, g_allocator, 40);
    list_t<char> held = {};
    list_init(&held, g_allocator);
    CHECK(list_reserve(&held, length));
    memcpy(held.data, text, length - 1);
    held.length = length - 1;
    char words[256];
    CHECK(git::_log_read(&reader, &held, words, sizeof(words)) && reader.records.length == 0 && reader.at == 0 && held.length == length - 1);
    list_free(&held);
    git::_log_reader_free(&reader);
    // refused: a short name, a parent short, two spaces between parents
    const char *const wrong[][10] = {
        {"0123", "", "A", "a@x", "1 1 +0000", "A", "a@x", "1 1 +0000", "s", ""},
        {H40, "0123", "A", "a@x", "1 1 +0000", "A", "a@x", "1 1 +0000", "s", ""},
        {H40, H40B "  " H40, "A", "a@x", "1 1 +0000", "A", "a@x", "1 1 +0000", "s", ""},
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(wrong); index++)
    {
        length = _nul_fields(wrong[index], 10, text, sizeof(text));
        CHECK(!_log_whole(text, length, &log));
    }
    // **A stranger's date is unknown, never a failure** (patch 2): what git prints for one it cannot read (empty), a time
    // past int64 (its stored digits whole, its raw date 0), a zone of nine digits, one past 59 minutes, one past +14:00,
    // a time that is no number, a field past its 64 bytes - each read as time and zone 0 with its bit, the commit after
    // it whole; and the farthest zones read.
    char past_bound[80];
    memset(past_bound, '1', sizeof(past_bound) - 1);
    past_bound[sizeof(past_bound) - 1] = 0;
    const char *const unread[] = {" ", "99999999999999999999 0 +0000", "1700000000 1700000000 +123456789", "1700000000 1700000000 +9999", "1700000000 1700000000 +1401", "1x 1x +0000", "1700000000", past_bound, ""};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(unread); index++)
    {
        for (uint32_t which = 0; which < 2; which++)
        {
            const char *const record[] = {H40, "", "A", "a@x", which ? "5 5 +0200" : unread[index], "C", "c@x", which ? unread[index] : "5 5 +0200", "s", "", H40B, H40, "B", "b@x", "7 7 -1200", "B", "b@x", "8 8 +1400", "after", ""};
            length = _nul_fields(record, PYCO_COUNT_OF(record), text, sizeof(text));
            git::log_t dated = {};
            CHECK(_log_whole(text, length, &dated, index % 2 == 1) && dated.commit_count == 2);
            if (dated.commit_count == 2)
            {
                const git::log_commit_t &stranger = dated.commits[0];
                const git::log_commit_t &after = dated.commits[1];
                uint32_t bit = which ? git::LOG_UNREAD_COMMITTER_DATE : git::LOG_UNREAD_AUTHOR_DATE;
                int64_t time = which ? stranger.committer_time : stranger.author_time;
                int32_t zone = which ? stranger.committer_zone : stranger.author_zone;
                int64_t other_time = which ? stranger.author_time : stranger.committer_time;
                int32_t other_zone = which ? stranger.author_zone : stranger.committer_zone;
                CHECK(stranger.cut == bit && time == 0 && zone == 0 && other_time == 5 && other_zone == 120 && _text_is(stranger.subject, "s"));
                CHECK(after.cut == 0 && after.author_time == 7 && after.author_zone == -720 && after.committer_time == 8 && after.committer_zone == 840 && _text_is(after.subject, "after"));
            }
            git::close(&dated);
        }
    }
    _log_cut_rules();
}

// One line of for-each-ref's: nine fields, NUL between them, a newline after.
static uint32_t _ref_line(char *text, size_t capacity, uint32_t at, const char *const *fields)
{
    for (uint32_t index = 0; index < 9; index++)
    {
        size_t length = strlen(fields[index]);
        memcpy(text + at, fields[index], length);
        at += (uint32_t)length;
        text[at++] = index < 8 ? 0 : '\n';
    }
    PYCO_UNUSED(capacity);
    return at;
}

static bool _parse_refs(const char *const (*lines)[9], uint32_t count, git::refs_t *refs)
{
    char *text = allocate_array<char>(g_allocator, 4096);
    uint32_t length = 0;
    for (uint32_t index = 0; index < count; index++)
    {
        length = _ref_line(text, 4096, length, lines[index]);
    }
    text[length] = 0;
    char words[256];
    bool parsed = git::_refs_parse(g_allocator, text, length, 40, true, refs, words, sizeof(words));
    if (!parsed)
    {
        free(g_allocator, text, 4096);
        return false;
    }
    refs->_text_bytes = 4096; // the buffer's own size, for close
    return true;
}

// for-each-ref's lines: a branch checked out and ahead, one behind, one ahead and behind, one gone, a remote's branch
// and its HEAD naming it, an annotated tag peeled and a lightweight one - and every track form git does not write
// refused, a translated one among them.
static void test_refs_rules()
{
    const char *const lines[][9] = {
        {"refs/heads/main", "commit", H40, "", "", "*", "refs/remotes/origin/main", "ahead 1", "third"},
        {"refs/heads/old", "commit", H40B, "", "", " ", "refs/remotes/origin/main", "behind 12", "second"},
        {"refs/heads/split", "commit", H40B, "", "", " ", "refs/remotes/origin/main", "ahead 2, behind 3", "second"},
        {"refs/heads/orphaned", "commit", H40B, "", "", " ", "refs/remotes/origin/gone", "gone", "second"},
        {"refs/heads/local", "commit", H40B, "", "", " ", "", "", "second"},
        {"refs/remotes/origin/HEAD", "commit", H40, "", "refs/remotes/origin/main", " ", "", "", "third"},
        {"refs/tags/v1", "tag", H40B, H40, "", " ", "", "", "the first release"},
        {"refs/tags/light", "commit", H40, "", "", " ", "", "", "third"},
    };
    git::refs_t refs = {};
    CHECK(_parse_refs(lines, PYCO_COUNT_OF(lines), &refs) && refs.ref_count == 8);
    if (refs.ref_count == 8)
    {
        const git::ref_t *ref = refs.refs;
        CHECK(ref[0].kind == git::ref_kind_t::branch && ref[0].head && ref[0].tracked && ref[0].ahead == 1 && ref[0].behind == 0 && _text_is(ref[0].upstream, "refs/remotes/origin/main"));
        CHECK(!ref[1].head && ref[1].tracked && ref[1].behind == 12 && ref[2].ahead == 2 && ref[2].behind == 3);
        CHECK(ref[3].gone && !ref[3].tracked && !ref[4].tracked && ref[4].upstream.length == 0);
        CHECK(ref[5].kind == git::ref_kind_t::remote && _text_is(ref[5].symbolic, "refs/remotes/origin/main"));
        CHECK(ref[6].kind == git::ref_kind_t::tag && _text_is(ref[6].object_type, "tag") && _text_is(ref[6].peeled, H40) && _text_is(ref[6].subject, "the first release"));
        CHECK(ref[7].peeled.length == 0 && _text_is(ref[7].object_type, "commit"));
    }
    git::close(&refs);
    // the track: every form git does not write refused - a translated one, a number missing, a comma without its space
    const char *tracks[] = {"voraus 1", "ahead", "ahead x", "ahead 1,behind 2", "behind 2, ahead 1", "[ahead 1]", "ahead -1"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(tracks); index++)
    {
        git::ref_t ref = {};
        CHECK(!git::_track_parse(string(tracks[index]), &ref));
    }
    // refused: a ref outside heads, remotes and tags; a short name; HEAD's mark something else; a field short
    const char *const outside[][9] = {{"refs/notes/commits", "commit", H40, "", "", " ", "", "", "notes"}};
    const char *const short_name[][9] = {{"refs/heads/main", "commit", "0123", "", "", " ", "", "", "s"}};
    const char *const mark[][9] = {{"refs/heads/main", "commit", H40, "", "", "+", "", "", "s"}};
    CHECK(!_parse_refs(outside, 1, &refs) && !_parse_refs(short_name, 1, &refs) && !_parse_refs(mark, 1, &refs));
    char *text = allocate_array<char>(g_allocator, 64);
    snprintf(text, 64, "refs/heads/main%ccommit\n", 0);
    char words[256];
    CHECK(!git::_refs_parse(g_allocator, text, 23, 40, true, &refs, words, sizeof(words)));
    free(g_allocator, text, 64);
}

static bool _parse_worktrees(const char *const *fields, uint32_t count, git::worktrees_t *worktrees, uint32_t cut = 0)
{
    char *text = allocate_array<char>(g_allocator, 4096);
    uint32_t length = _nul_fields(fields, count, text, 4096);
    char words[256];
    bool parsed = git::_worktrees_parse(g_allocator, text, length - cut, 40, worktrees, words, sizeof(words));
    if (!parsed)
    {
        free(g_allocator, text, 4096);
        return false;
    }
    worktrees->_text_bytes = 4096;
    return true;
}

// stash list's records as `-z --format=%gd%x1f%H%x1f%ct%x1f%gs` writes them, each ended by a zero: parsed into entries,
// each with its commit's name (40 hex here); a subject holding a unit separator kept whole; a record cut short, out of
// order, with a name not of its form or of another form refused in words; past STASH_LIST_MAXIMUM the oldest left out
// and `more` said.
static bool _parse_stashes(const char *text, uint32_t length, git::stash_list_t *stashes, char *words, size_t capacity)
{
    char *copy = (char *)allocate(g_allocator, (size_t)length + 1, 1);
    memcpy(copy, text, length);
    copy[length] = 0;
    bool parsed = git::_stash_list_parse(g_allocator, copy, length, 40, stashes, words, capacity);
    if (!parsed)
    {
        free(g_allocator, copy, (size_t)length + 1);
    }
    return parsed;
}

// **Sync's rules, no git** (slice 2): push --porcelain's line for a ref, the two marker lists on canned untranslated
// lines and one that is neither, the words a refusal shows, the network part's error stream split into progress and the
// ring, the refs before and after compared, and the branch's for-each-ref line.
static void test_sync_rules()
{
    git::sync_refusal_t refusal = git::sync_refusal_t::none;
    git::ref_change_t change = git::ref_change_t::added;
    bool changed = false;
    char reason[256];
    string_t main_ref = string("refs/heads/main");
    const char *moved = "To /tmp/origin.git\n \trefs/heads/main:refs/heads/main\t1111111..2222222\nDone\n";
    CHECK(git::_push_porcelain_parse(moved, (uint32_t)strlen(moved), main_ref, &refusal, &change, &changed, reason, sizeof(reason)) && refusal == git::sync_refusal_t::none && changed && change == git::ref_change_t::moved);
    const char *added = "*\trefs/heads/main:refs/heads/main\t[new branch]\nDone\n";
    CHECK(git::_push_porcelain_parse(added, (uint32_t)strlen(added), main_ref, &refusal, &change, &changed, reason, sizeof(reason)) && changed && change == git::ref_change_t::added);
    const char *level = "=\trefs/heads/main:refs/heads/main\t[up to date]\nDone\n";
    CHECK(git::_push_porcelain_parse(level, (uint32_t)strlen(level), main_ref, &refusal, &change, &changed, reason, sizeof(reason)) && refusal == git::sync_refusal_t::none && !changed);
    const char *rejected = "!\trefs/heads/main:refs/heads/main\t[rejected] (fetch first)\nDone\n";
    CHECK(git::_push_porcelain_parse(rejected, (uint32_t)strlen(rejected), main_ref, &refusal, &change, &changed, reason, sizeof(reason)) && refusal == git::sync_refusal_t::rejected && _same(reason, "fetch first"));
    const char *declined = "!\trefs/heads/main:refs/heads/main\t[remote rejected] (pre-receive hook declined)\nDone\n";
    CHECK(git::_push_porcelain_parse(declined, (uint32_t)strlen(declined), main_ref, &refusal, &change, &changed, reason, sizeof(reason)) && refusal == git::sync_refusal_t::remote_rejected && _same(reason, "pre-receive hook declined"));
    const char *other = " \trefs/heads/other:refs/heads/other\t1111111..2222222\nDone\n";
    CHECK(!git::_push_porcelain_parse(other, (uint32_t)strlen(other), main_ref, &refusal, &change, &changed, reason, sizeof(reason))); // a line for another ref is not this one's
    char *long_line = (char *)calloc(6000, 1);
    memset(long_line, 'x', 5990);
    memcpy(long_line, " \trefs/heads/main:refs/heads/main\t", 34);
    CHECK(!git::_push_porcelain_parse(long_line, (uint32_t)strlen(long_line), main_ref, &refusal, &change, &changed, reason, sizeof(reason))); // past 4 KiB: no form it reads
    free(long_line);

    // The two marker lists, on the words git, curl and OpenSSH say in the C locale - and one line that is neither.
    const char *lines[][2] = {
        {"fatal: could not read Username for 'https://example.com': terminal prompts disabled\n", "credentials"},
        {"git@example.com: Permission denied (publickey).\nfatal: Could not read from remote repository.\n", "credentials"},
        {"ssh: Could not resolve hostname example.invalid: nodename nor servname provided, or not known\n", "unreachable"},
        {"fatal: unable to access 'https://x/': Failed to connect to x port 443 after 2 ms: Connection refused\n", "unreachable"},
        {"fatal: '/nowhere' does not appear to be a git repository\n", "failed"},
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(lines); index++)
    {
        git::sync_refusal_t read = git::_sync_words_refusal(lines[index][0], (uint32_t)strlen(lines[index][0]));
        const char *name = read == git::sync_refusal_t::credentials ? "credentials" : read == git::sync_refusal_t::unreachable ? "unreachable"
                                                                                                                               : "failed";
        CHECK(_same(name, lines[index][1]));
    }

    // The words a refusal shows: the last fatal: or error: line, else the last line.
    char words[git::SYNC_WORDS_BYTES];
    const char *ring = "remote: Counting objects: 3\nfatal: the first\nhint: a hint\nerror: the last\nhint: after\n";
    git::_sync_words(ring, (uint32_t)strlen(ring), words, sizeof(words));
    CHECK(_same(words, "error: the last"));
    const char *plain = "remote: one\nremote: two\n";
    git::_sync_words(plain, (uint32_t)strlen(plain), words, sizeof(words));
    CHECK(_same(words, "remote: two"));

    // The error stream as it comes, in pieces: progress lines (\r) apart, the newest kept; the rest the ring's, escaped.
    git::_sync_state_t *sync = (git::_sync_state_t *)calloc(1, sizeof(git::_sync_state_t));
    const char *said = "Receiving objects:  10% (1/10)\rReceiving obj";
    git::_sync_error_read(sync, said, (uint32_t)strlen(said));
    CHECK(_same(sync->progress, "Receiving objects:  10% (1/10)") && sync->ring_length == 0);
    said = "ects: 100% (10/10), done.\nfatal: bell \x07 here\n";
    git::_sync_error_read(sync, said, (uint32_t)strlen(said));
    CHECK(sync->ring_length && memcmp(sync->ring, "Receiving objects: 100% (10/10), done.\nfatal: bell \\x07 here\n", sync->ring_length) == 0);
    // ... and a ring that overflows lets its oldest lines go, whole
    for (uint32_t line = 0; line < 400; line++)
    {
        char text[32];
        snprintf(text, sizeof(text), "remote: line %u\n", line);
        git::_sync_error_read(sync, text, (uint32_t)strlen(text));
    }
    CHECK(sync->ring_length <= sizeof(sync->ring) && memcmp(sync->ring, "remote: line ", 13) == 0 && memcmp(sync->ring + sync->ring_length - 17, "remote: line 399\n", 17) == 0);
    free(sync);

    // The refs before and after: moved, removed, added - by name, in for-each-ref's order.
    const char *before = "1111111111111111111111111111111111111111 refs/remotes/o/a\n2222222222222222222222222222222222222222 refs/remotes/o/b\n3333333333333333333333333333333333333333 refs/tags/same\n";
    const char *after = "4444444444444444444444444444444444444444 refs/remotes/o/a\n5555555555555555555555555555555555555555 refs/remotes/o/c\n3333333333333333333333333333333333333333 refs/tags/same\n";
    list_t<git::_sync_change_span_t> changes = {};
    list_t<char> text = {};
    list_init(&changes, g_allocator, 4);
    list_init(&text, g_allocator, 64);
    bool more = false;
    bool room_refused = false;
    CHECK(git::_refs_diff(before, (uint32_t)strlen(before), after, (uint32_t)strlen(after), &changes, &text, &more, &room_refused) && changes.length == 3 && !more);
    CHECK(changes.length == 3 && changes.data[0].change == git::ref_change_t::moved && strcmp(text.data + changes.data[0].name, "refs/remotes/o/a") == 0 && strcmp(text.data + changes.data[0].new_name, "4444444444444444444444444444444444444444") == 0);
    CHECK(changes.length == 3 && changes.data[1].change == git::ref_change_t::removed && strcmp(text.data + changes.data[1].name, "refs/remotes/o/b") == 0 && changes.data[1].new_length == 0);
    CHECK(changes.length == 3 && changes.data[2].change == git::ref_change_t::added && strcmp(text.data + changes.data[2].name, "refs/remotes/o/c") == 0 && changes.data[2].old_length == 0);
    list_clear(&changes);
    list_clear(&text);
    const char *unordered = "1111111111111111111111111111111111111111 refs/remotes/o/b\n2222222222222222222222222222222222222222 refs/remotes/o/a\n";
    CHECK(!git::_refs_diff("", 0, unordered, (uint32_t)strlen(unordered), &changes, &text, &more, &room_refused)); // not its order: refused
    const char *not_form = "zz refs/remotes/o/a\n";
    list_clear(&changes);
    list_clear(&text);
    CHECK(!git::_refs_diff("", 0, not_form, (uint32_t)strlen(not_form), &changes, &text, &more, &room_refused));
    // 1,001 added: 1,000 said, and `more`
    char *many = (char *)calloc(1001 * 64, 1);
    uint32_t written = 0;
    for (uint32_t index = 0; index < 1001; index++)
    {
        written += (uint32_t)snprintf(many + written, 64, "1111111111111111111111111111111111111111 refs/tags/t%05u\n", index);
    }
    list_clear(&changes);
    list_clear(&text);
    more = false;
    CHECK(git::_refs_diff("", 0, many, written, &changes, &text, &more, &room_refused) && changes.length == git::SYNC_CHANGES_MAXIMUM && more);
    free(many);
    list_free(&changes);
    list_free(&text);

    // The branch's line: its fields, NUL-separated.
    const char line[] = "refs/heads/main\0refs/remotes/origin/main\0origin\0refs/heads/main\0behind 2";
    string_t ref = {};
    string_t upstream = {};
    string_t remote = {};
    string_t merge = {};
    string_t track = {};
    CHECK(git::_branch_line_parse({line, (uint32_t)sizeof(line) - 1}, &ref, &upstream, &remote, &merge, &track) && _text_is(upstream, "refs/remotes/origin/main") && _text_is(remote, "origin") && _text_is(track, "behind 2"));
    const char short_line[] = "refs/heads/main\0refs/remotes/origin/main";
    CHECK(!git::_branch_line_parse({short_line, (uint32_t)sizeof(short_line) - 1}, &ref, &upstream, &remote, &merge, &track));
}

// A switch's refusal read from git's own words in the C locale (shown by hand, git 2.50.1): local changes, untracked files,
// and every other refusal failed.
static void test_switch_rules()
{
    const char local[] = "error: Your local changes to the following files would be overwritten by checkout:\n\tf\nPlease commit your changes or stash them before you switch branches.\nAborting\n";
    const char untracked[] = "error: The following untracked working tree files would be overwritten by checkout:\n\tn\nPlease move or remove them before you switch branches.\nAborting\n";
    const char gone[] = "fatal: invalid reference: nope\n";
    const char elsewhere[] = "fatal: 'other' is already used by worktree at '/tmp/wt'\n";
    CHECK(git::_switch_refusal(local, sizeof(local) - 1) == git::switch_refusal_t::local_changes);
    CHECK(git::_switch_refusal(untracked, sizeof(untracked) - 1) == git::switch_refusal_t::untracked_overwritten);
    CHECK(git::_switch_refusal(gone, sizeof(gone) - 1) == git::switch_refusal_t::failed && git::_switch_refusal(elsewhere, sizeof(elsewhere) - 1) == git::switch_refusal_t::failed);
    CHECK(git::_switch_refusal(nullptr, 0) == git::switch_refusal_t::failed && git::_switch_refusal("", 0) == git::switch_refusal_t::failed);
}

static void test_stash_list_rules()
{
    char words[256] = {};
    git::stash_list_t stashes = {};
    static const char two[] = "stash@{0}\x1f"
                              "1111111111111111111111111111111111111111\x1f"
                              "1794948067\x1f"
                              "On main: two\x1fwith a separator\0stash@{1}\x1f"
                              "2222222222222222222222222222222222222222\x1f"
                              "1794948000\x1f"
                              "WIP on main: 1a2b3c4 first\0";
    CHECK(_parse_stashes(two, sizeof(two) - 1, &stashes, words, sizeof(words)) && stashes.entry_count == 2 && !stashes.more);
    if (stashes.entry_count == 2)
    {
        CHECK(stashes.entries[0].index == 0 && stashes.entries[0].time == 1794948067 && _text_is(stashes.entries[0].subject, "On main: two\x1fwith a separator"));
        CHECK(stashes.entries[1].index == 1 && stashes.entries[1].time == 1794948000 && _name_is(stashes.entries[1].subject, "WIP on main: 1a2b3c4 first"));
        CHECK(_text_is(stashes.entries[0].object_name, "1111111111111111111111111111111111111111") && _text_is(stashes.entries[1].object_name, "2222222222222222222222222222222222222222"));
    }
    git::close(&stashes);
    CHECK(_parse_stashes("", 0, &stashes, words, sizeof(words)) && stashes.entry_count == 0 && !stashes.more); // no stash: an answer
    git::close(&stashes);

    static const char cut[] = "stash@{0}\x1f"
                              "1111111111111111111111111111111111111111\x1f"
                              "1794948067\x1f"
                              "On main: cut";
    CHECK(!_parse_stashes(cut, sizeof(cut) - 1, &stashes, words, sizeof(words)) && strstr(words, "cut short"));
    static const char skipped[] = "stash@{1}\x1f"
                                  "1111111111111111111111111111111111111111\x1f"
                                  "1794948067\x1f"
                                  "On main: one\0";
    CHECK(!_parse_stashes(skipped, sizeof(skipped) - 1, &stashes, words, sizeof(words)) && strstr(words, "not stash list's"));
    static const char no_time[] = "stash@{0}\x1f"
                                  "1111111111111111111111111111111111111111\x1f\x1f"
                                  "On main: one\0";
    static const char not_hex[] = "stash@{0}\x1f"
                                  "111111111111111111111111111111111111111g\x1f"
                                  "1794948067\x1f"
                                  "On main: one\0";
    CHECK(!_parse_stashes(not_hex, sizeof(not_hex) - 1, &stashes, words, sizeof(words)) && strstr(words, "not stash list's")); // a name not of its form
    static const char short_name[] = "stash@{0}\x1f"
                                     "1111\x1f"
                                     "1794948067\x1f"
                                     "On main: one\0";
    CHECK(!_parse_stashes(short_name, sizeof(short_name) - 1, &stashes, words, sizeof(words)) && strstr(words, "not stash list's"));
    CHECK(!_parse_stashes(no_time, sizeof(no_time) - 1, &stashes, words, sizeof(words)) && strstr(words, "not stash list's"));
    static const char other[] = "refs/stash@{0}\x1f"
                                "1111111111111111111111111111111111111111\x1f"
                                "1794948067\x1f"
                                "On main: one\0";
    CHECK(!_parse_stashes(other, sizeof(other) - 1, &stashes, words, sizeof(words)) && strstr(words, "not stash list's"));
    static const char no_separator[] = "stash@{0} 1794948067 On main: one\0";
    CHECK(!_parse_stashes(no_separator, sizeof(no_separator) - 1, &stashes, words, sizeof(words)));

    // One past the maximum, as --max-count=1001 gives: the newest STASH_LIST_MAXIMUM kept, `more` said.
    uint32_t records = git::STASH_LIST_MAXIMUM + 1;
    size_t room = (size_t)records * 96;
    char *many = (char *)allocate(g_allocator, room, 1);
    CHECK(many != nullptr);
    if (!many)
    {
        return;
    }
    uint32_t length = 0;
    for (uint32_t index = 0; index < records; index++)
    {
        length += (uint32_t)snprintf(many + length, room - length, "stash@{%u}\x1f"
                                                                   "1111111111111111111111111111111111111111\x1f%u\x1fOn main: %u",
                                     index, 1794948067u - index, index) +
                  1; // the zero snprintf wrote ends it
    }
    CHECK(_parse_stashes(many, length, &stashes, words, sizeof(words)) && stashes.entry_count == git::STASH_LIST_MAXIMUM && stashes.more);
    CHECK(stashes.entry_count == git::STASH_LIST_MAXIMUM && stashes.entries[git::STASH_LIST_MAXIMUM - 1].index == git::STASH_LIST_MAXIMUM - 1);
    git::close(&stashes);
    free(g_allocator, many, room);
}

// worktree list's records: the main one on a branch, one detached and locked with a reason of two lines, one
// prunable, a bare one, a field git may add later skipped - and records it never writes refused.
static void test_worktrees_rules()
{
    const char *const fields[] = {
        "worktree /work/main",
        "HEAD " H40,
        "branch refs/heads/main",
        nullptr,
        "worktree /work/detached",
        "HEAD " H40B,
        "detached",
        "locked on a usb disk\nsince monday",
        nullptr,
        "worktree /work/gone",
        "HEAD " H40,
        "branch refs/heads/gone",
        "prunable gitdir file points to non-existent location",
        "a-field-git-adds-later",
        nullptr,
        "worktree /work/bare.git",
        "bare",
        nullptr,
    };
    git::worktrees_t worktrees = {};
    CHECK(_parse_worktrees(fields, PYCO_COUNT_OF(fields), &worktrees) && worktrees.worktree_count == 4);
    if (worktrees.worktree_count == 4)
    {
        const git::worktree_t *tree = worktrees.worktrees;
        CHECK(_text_is(tree[0].path, "/work/main") && _text_is(tree[0].head, H40) && _text_is(tree[0].branch, "refs/heads/main") && !tree[0].detached && !tree[0].locked);
        CHECK(tree[1].detached && tree[1].branch.length == 0 && tree[1].locked && _text_is(tree[1].locked_reason, "on a usb disk\nsince monday"));
        CHECK(tree[2].prunable && _text_is(tree[2].prunable_reason, "gitdir file points to non-existent location") && !tree[2].locked);
        CHECK(tree[3].bare && tree[3].head.length == 0);
    }
    git::close(&worktrees);
    const char *const locked[] = {"worktree /work/x", "HEAD " H40, "detached", "locked", nullptr};
    CHECK(_parse_worktrees(locked, PYCO_COUNT_OF(locked), &worktrees) && worktrees.worktrees[0].locked && worktrees.worktrees[0].locked_reason.length == 0);
    git::close(&worktrees);
    CHECK(_parse_worktrees(nullptr, 0, &worktrees) && worktrees.worktree_count == 0);
    git::close(&worktrees);
    // refused: a field before any worktree; a relative path; a branch outside refs/heads; a short HEAD; cut short
    const char *const before[] = {"HEAD " H40, nullptr};
    const char *const relative[] = {"worktree work/x", "HEAD " H40, nullptr};
    const char *const outside[] = {"worktree /work/x", "HEAD " H40, "branch main", nullptr};
    const char *const short_head[] = {"worktree /work/x", "HEAD 0123", nullptr};
    CHECK(!_parse_worktrees(before, 2, &worktrees) && !_parse_worktrees(relative, 3, &worktrees) && !_parse_worktrees(outside, 4, &worktrees) && !_parse_worktrees(short_head, 3, &worktrees));
    CHECK(!_parse_worktrees(locked, PYCO_COUNT_OF(locked), &worktrees, 1));
}

// The entry for `path` in a status, or null.
static const git::status_entry_t *_entry(const git::status_t &status, const char *path, size_t length = 0)
{
    length = length ? length : strlen(path);
    for (uint32_t index = 0; index < status.entry_count; index++)
    {
        if (status.entries[index].path.length == length && memcmp(status.entries[index].path.data, path, length) == 0)
        {
            return &status.entries[index];
        }
    }
    return nullptr;
}

// A repository's status asked, waited for and taken: -> true when it was answered.
static bool _status_of(git::context_t context, const char *root, git::status_t *status)
{
    git::repository_t repository = git::open(context, root);
    git::request_t asked = git::status(context, repository);
    bool answered = git::wait(context, asked, 30.0) && git::take(context, asked, status);
    git::close(context, repository);
    return answered;
}

static bool _commit_all(const char *root, const char *message)
{
    const char *add[] = {"add", "-A"};
    const char *commit[] = {"commit", "-q", "-m", message};
    return _git(root, add, PYCO_COUNT_OF(add)) == 0 && _git(root, commit, PYCO_COUNT_OF(commit)) == 0;
}

// A status kept as asked: the request made, waited for and taken - false where it could not be made or failed.
static bool _status_kept(git::context_t context, git::repository_t repository, string_t path, git::untracked_t untracked, git::status_t *status)
{
    git::request_t asked = git::status(context, repository, path, untracked);
    return handle_is_valid(asked.handle) && git::wait(context, asked, 30.0) && git::take(context, asked, status);
}

// **A status kept to a path, with the untracked mode the app chooses** (pyco_git G1, G2): `a/one.txt` and
// `b/two.txt` committed and both changed; `u/` holding three untracked files; untracked `d*` and `dx`.
// - kept to `a`: a's file alone, and the branch line still the repository's;
// - untracked `all`: u's three files; `normal`: the one entry `u/`; `none`: no untracked entry;
// - kept to `d*`, literally: `d*` alone, never `dx` - no pattern;
// - a path with a zero byte: refused in words, no request.
static void test_status_kept(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("status-kept", root, sizeof(root)));
    char path[PATH_MAX];
    const char *const committed[] = {"a/one.txt", "b/two.txt"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(committed); index++)
    {
        _join(path, sizeof(path), root, committed[index]);
        char parent[PATH_MAX];
        snprintf(parent, sizeof(parent), "%s/%c", root, committed[index][0]);
        filesystem::make_directory(parent);
        CHECK(filesystem::write_text(path, "one\n"));
    }
    CHECK(_commit_all(root, "two folders"));
    for (uint32_t index = 0; index < PYCO_COUNT_OF(committed); index++)
    {
        _join(path, sizeof(path), root, committed[index]);
        CHECK(filesystem::write_text(path, "two\n"));
    }
    _join(path, sizeof(path), root, "u");
    filesystem::make_directory(path);
    const char *const loose[] = {"u/x", "u/y", "u/z", "d*", "dx"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(loose); index++)
    {
        _join(path, sizeof(path), root, loose[index]);
        CHECK(filesystem::write_text(path, "new\n"));
    }
    git::repository_t repository = git::open(context, root);
    git::status_t status = {};

    CHECK(_status_kept(context, repository, string("a"), git::untracked_t::all, &status));
    CHECK(status.entry_count == 1 && _entry(status, "a/one.txt") && _text_is(status.branch, "main"));
    git::close(&status);

    CHECK(_status_kept(context, repository, {}, git::untracked_t::all, &status));
    CHECK(_entry(status, "u/x") && _entry(status, "u/y") && _entry(status, "u/z") && !_entry(status, "u/") && status.entry_count == 7);
    git::close(&status);
    CHECK(_status_kept(context, repository, {}, git::untracked_t::normal, &status));
    const git::status_entry_t *folder = _entry(status, "u/");
    CHECK(folder && folder->kind == git::entry_kind_t::untracked && !_entry(status, "u/x") && status.entry_count == 5);
    git::close(&status);
    CHECK(_status_kept(context, repository, {}, git::untracked_t::none, &status));
    bool untracked = false;
    for (uint32_t index = 0; index < status.entry_count; index++)
    {
        untracked = untracked || status.entries[index].kind == git::entry_kind_t::untracked;
    }
    CHECK(!untracked && status.entry_count == 2);
    git::close(&status);

    CHECK(_status_kept(context, repository, string("d*"), git::untracked_t::all, &status));
    CHECK(status.entry_count == 1 && _entry(status, "d*") && !_entry(status, "dx"));
    git::close(&status);

    const char zeroed[] = {'a', 0, 'b'};
    git::request_t refused = git::status(context, repository, {zeroed, 3});
    CHECK(!handle_is_valid(refused.handle) && strstr(error(), "zero byte"));
    git::close(context, repository);
}

static void test_status(git::context_t context)
{
    // a rename staged, a change not staged, a name with an é and a newline changed, two files untracked
    char root[PATH_MAX];
    CHECK(_repository("changes", root, sizeof(root)));
    char path[PATH_MAX];
    const char odd[] = "n\xc3\xa9w\nline.txt";
    _join(path, sizeof(path), root, odd);
    CHECK(filesystem::write_text(path, "odd\n"));
    _join(path, sizeof(path), root, "moved.txt");
    CHECK(filesystem::write_text(path, "a file that moves\nwith enough lines\nto be found again\n"));
    CHECK(_commit_all(root, "second"));
    const char *move[] = {"mv", "moved.txt", "arrived.txt"};
    CHECK(_git(root, move, PYCO_COUNT_OF(move)) == 0);
    _join(path, sizeof(path), root, "file.txt");
    CHECK(filesystem::write_text(path, "one\ntwo\n"));
    _join(path, sizeof(path), root, odd);
    CHECK(filesystem::write_text(path, "odd, changed\n"));
    _join(path, sizeof(path), root, "untracked.txt");
    CHECK(filesystem::write_text(path, "new\n"));
    _join(path, sizeof(path), root, "dir");
    filesystem::make_directory(path);
    _join(path, sizeof(path), root, "dir/deep.txt");
    CHECK(filesystem::write_text(path, "deep\n"));

    git::status_t status = {};
    CHECK(_status_of(context, root, &status));
    CHECK(_text_is(status.branch, "main") && status.commit.length == 40 && !status.initial && !status.detached && status.upstream.length == 0 && !status.ahead_behind && status.stashes == 0);
    const git::status_entry_t *entry = _entry(status, "arrived.txt");
    CHECK(entry && entry->kind == git::entry_kind_t::renamed && entry->staged == git::change_t::renamed && _text_is(entry->original_path, "moved.txt") && entry->score == 100);
    entry = _entry(status, "file.txt");
    CHECK(entry && entry->kind == git::entry_kind_t::changed && entry->staged == git::change_t::unchanged && entry->unstaged == git::change_t::modified && entry->objects[0].length == 40);
    entry = _entry(status, odd, sizeof(odd) - 1);
    CHECK(entry && entry->unstaged == git::change_t::modified); // its bytes, as git gives them with -z
    entry = _entry(status, "untracked.txt");
    CHECK(entry && entry->kind == git::entry_kind_t::untracked);
    entry = _entry(status, "dir/deep.txt");
    CHECK(entry && entry->kind == git::entry_kind_t::untracked); // --untracked-files=all: the file, not its directory
    CHECK(status.entry_count == 5);
    git::close(&status);

    // a conflict: both sides changed one line
    char conflict[PATH_MAX];
    CHECK(_repository("conflict", conflict, sizeof(conflict)));
    const char *branch[] = {"branch", "theirs"};
    CHECK(_git(conflict, branch, PYCO_COUNT_OF(branch)) == 0);
    _join(path, sizeof(path), conflict, "file.txt");
    CHECK(filesystem::write_text(path, "ours\n") && _commit_all(conflict, "ours"));
    const char *checkout[] = {"checkout", "-q", "theirs"};
    CHECK(_git(conflict, checkout, PYCO_COUNT_OF(checkout)) == 0);
    // theirs also makes the file executable - on disk, so the work tree agrees with what is committed and the checkout
    // back is clean - so the three stages' modes are not all one
    CHECK(filesystem::write_text(path, "theirs\n") && chmod(path, 0755) == 0 && _commit_all(conflict, "theirs"));
    const char *back[] = {"checkout", "-q", "main"};
    const char *merge[] = {"merge", "-q", "theirs"};
    CHECK(_git(conflict, back, PYCO_COUNT_OF(back)) == 0 && _git(conflict, merge, PYCO_COUNT_OF(merge)) != 0);
    CHECK(_status_of(context, conflict, &status));
    entry = _entry(status, "file.txt");
    CHECK(entry && entry->kind == git::entry_kind_t::unmerged && entry->staged == git::change_t::unmerged && entry->unstaged == git::change_t::unmerged);
    CHECK(entry && entry->objects[0].length == 40 && entry->objects[1].length == 40 && entry->objects[2].length == 40);
    CHECK(entry && entry->modes[0] == 0100644 && entry->modes[1] == 0100644 && entry->modes[2] == 0100755); // the base, ours, theirs
    git::close(&status);

    // a submodule with a change in it (the first fixture)
    char top[PATH_MAX];
    _join(path, sizeof(path), g_scratch, "top");
    CHECK(realpath(path, top) != nullptr);
    _join(path, sizeof(path), top, "inner/file.txt");
    CHECK(filesystem::write_text(path, "changed inside\n"));
    CHECK(_status_of(context, top, &status));
    entry = _entry(status, "inner");
    CHECK(entry && entry->submodule && entry->submodule_tracked_changes && entry->modes[1] == 0160000);
    git::close(&status);

    // an upstream it is ahead of, and a stash
    char tracking[PATH_MAX];
    CHECK(_repository("tracking", tracking, sizeof(tracking)));
    const char *base[] = {"branch", "base"};
    const char *upstream[] = {"branch", "-q", "--set-upstream-to=base"};
    CHECK(_git(tracking, base, PYCO_COUNT_OF(base)) == 0 && _git(tracking, upstream, PYCO_COUNT_OF(upstream)) == 0);
    _join(path, sizeof(path), tracking, "file.txt");
    CHECK(filesystem::write_text(path, "ahead\n") && _commit_all(tracking, "ahead"));
    CHECK(filesystem::write_text(path, "stashed\n"));
    const char *stash[] = {"stash", "-q"};
    CHECK(_git(tracking, stash, PYCO_COUNT_OF(stash)) == 0);
    CHECK(_status_of(context, tracking, &status));
    CHECK(_text_is(status.upstream, "base") && status.ahead_behind && status.ahead == 1 && status.behind == 0 && status.stashes == 1 && status.entry_count == 0);
    git::close(&status);

    // a repository with no commit yet
    char fresh[PATH_MAX];
    _join(path, sizeof(path), g_scratch, "fresh");
    const char *init[] = {"init", "-q", "-b", "main", "--template=", path};
    CHECK(_git(g_scratch, init, PYCO_COUNT_OF(init)) == 0 && realpath(path, fresh));
    CHECK(_status_of(context, fresh, &status));
    CHECK(status.initial && status.commit.length == 0 && _text_is(status.branch, "main") && status.entry_count == 0);
    git::close(&status);
}

// **Read-only means the index is never written.** A file whose stat no longer matches the index makes a plain
// `git status` refresh the index and write it back - the optional lock; status() asks with --no-optional-locks and
// leaves it as it was. The plain write is shown after, so the case asks of a condition that is there.
static void test_status_locks(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("locks", root, sizeof(root)));
    char file[PATH_MAX];
    char index[PATH_MAX];
    _join(file, sizeof(file), root, "file.txt");
    _join(index, sizeof(index), root, ".git/index");
    struct timeval later[2] = {{2000000000, 0}, {2000000000, 0}}; // the file's stat moved, its contents not
    struct timeval long_ago[2] = {{978307200, 0}, {978307200, 0}};
    CHECK(utimes(file, later) == 0 && utimes(index, long_ago) == 0);
    git::status_t status = {};
    CHECK(_status_of(context, root, &status) && status.entry_count == 0);
    git::close(&status);
    struct stat information = {};
    CHECK(stat(index, &information) == 0 && information.st_mtime == 978307200);
    const char *plain[] = {"status", "--porcelain=v2"};
    CHECK(_git(root, plain, PYCO_COUNT_OF(plain)) == 0);
    CHECK(stat(index, &information) == 0 && information.st_mtime != 978307200);
}

// The request model: take before the answer, done polled, an answer parsed on a worker, a cancel, and a request left to
// destroy - every one let go, as the leak check says.
static void test_requests(git::context_t context)
{
    char root[PATH_MAX];
    _join(root, sizeof(root), g_scratch, "changes");
    char real[PATH_MAX];
    CHECK(realpath(root, real) != nullptr);
    git::repository_t repository = git::open(context, real);

    git::request_t asked = git::status(context, repository);
    git::status_t status = {};
    if (!git::done(context, asked))
    {
        CHECK(!git::take(context, asked, &status) && strstr(error(), "has not come yet") && !status.entries);
    }
    float64_t until = now() + 30.0;
    while (!git::done(context, asked) && now() < until)
    {
        thread_sleep(1); // as a frame would ask again
    }
    CHECK(git::take(context, asked, &status) && status.entry_count == 5);
    git::close(&status);
    CHECK(!git::take(context, asked, &status) && strstr(error(), "no such request")); // taken once

    // parsed on a worker of the jobs context the description names
    jobs::context_t workers = jobs::create({.worker_count = 2, .name = "git-tests", .allocator = g_allocator});
    git::context_t parsing = git::create({.allocator = g_allocator, .jobs = workers});
    git::repository_t there = git::open(parsing, real);
    asked = git::status(parsing, there);
    CHECK(git::wait(parsing, asked, 30.0) && git::take(parsing, asked, &status) && status.entry_count == 5 && _entry(status, "arrived.txt"));
    git::close(&status);
    // parsed on a worker and never taken: let go by cancel, and by destroy - the leak check says both
    git::request_t answered = git::status(parsing, there);
    CHECK(git::wait(parsing, answered, 30.0));
    git::cancel(parsing, answered);
    git::request_t left = git::status(parsing, there);
    CHECK(git::wait(parsing, left, 30.0));
    git::request_t running = git::status(parsing, there);
    git::destroy(parsing); // one parsed and never taken, one maybe still running: killed, its answer let go
    jobs::destroy(workers);
    PYCO_UNUSED(running);

    git::request_t cancelled = git::status(context, repository);
    git::cancel(context, cancelled);
    CHECK(!git::done(context, cancelled) && !git::take(context, cancelled, &status));
    asked = git::status(context, repository);
    CHECK(git::wait(context, asked, 30.0));
    git::cancel(context, asked); // answered and never taken
    git::request_t refused = git::status(context, git::repository_t{});
    CHECK(!handle_is_valid(refused.handle) && strstr(error(), "no such repository"));
    git::close(context, repository);
}

// ---- blobs and entries, through git ----

// An object's name, as `git rev-parse <spec>` gives it, into `name`. -> true when git named one.
static bool _object_of(const char *root, const char *spec, char *name, size_t capacity)
{
    const char *arguments[] = {"rev-parse", "--verify", "-q", spec};
    return _git(root, arguments, PYCO_COUNT_OF(arguments), name, capacity) == 0 && name[0];
}

// A blob asked by its name - with a path, as checkout writes it - waited for and taken: -> true when it was answered.
static bool _blob_of(git::context_t context, git::repository_t repository, const char *name, git::blob_t *blob, const char *path = nullptr)
{
    git::request_t asked = git::blob(context, repository, string(name), string(path));
    return git::wait(context, asked, 30.0) && git::take(context, asked, blob);
}

static bool _bytes_are(string_t bytes, const char *expected, uint32_t length) { return bytes.length == length && memcmp(bytes.data, expected, length) == 0 && bytes.data[length] == 0; }

// The fixtures' big files: byte n is n % 251, so a byte out of place shows.
static char *_pattern(uint32_t size)
{
    char *bytes = allocate_array<char>(g_allocator, size);
    for (uint32_t index = 0; index < size; index++)
    {
        bytes[index] = (char)(index % 251);
    }
    return bytes;
}

static bool _pattern_is(string_t bytes, uint32_t size)
{
    bool same = bytes.length == size && bytes.data[size] == 0;
    for (uint32_t index = 0; same && index < size; index++)
    {
        same = bytes.data[index] == (char)(index % 251);
    }
    return same;
}

static const char _BINARY[] = {'a', 0, 'b', '\r', '\n', 'c', '\r'}; // a NUL, a lone CR, a CRLF, no newline at the end
constexpr uint32_t _BIG_BYTES = 3u << 20;                           // spans many reads
constexpr uint32_t _HUGE_BYTES = 16u << 20;                         // four times what a cat-file child holds back

// The repository's cat-file child, read through the library's own records, and the process context it runs on.
static process::process_t _cat_file(git::context_t context, git::repository_t repository)
{
    git::git_context_t *state = git::_context(context);
    lock(state->mutex);
    git::_repository_slot_t *slot = pool_get(&state->repositories, repository.handle);
    process::process_t child = slot ? slot->batch.child : process::process_t{};
    unlock(state->mutex);
    return child;
}

// The fixture of every blob case: text, bytes no text holds, nothing, one byte, 3 and 16 MiB, a path with a space,
// one with a wildcard beside the path it would match, one starting with ':' (a pathspec's magic), and two files git
// converts at checkout - an `eol=crlf` attribute and a smudge filter of the repository's own configuration.
static bool _blobs_repository(char *root, size_t capacity)
{
    bool made = _repository("blobs", root, capacity);
    char path[PATH_MAX];
    const struct
    {
        const char *name;
        const char *text;
    } files[] = {{"empty.txt", ""}, {"one.txt", "x"}, {"a b.txt", "one\ntwo\n"}, {"crlf.txt", "x\ny\n"}, {"s.up", "secret\n"}, {":colon.txt", "colon\n"}, {"d/a*b", "star\n"}, {"d/axb", "axb\n"}, {".gitattributes", "crlf.txt text eol=crlf\n*.up filter=up\n"}};
    _join(path, sizeof(path), root, "d");
    filesystem::make_directory(path);
    for (uint32_t index = 0; index < PYCO_COUNT_OF(files); index++)
    {
        _join(path, sizeof(path), root, files[index].name);
        made = made && filesystem::write_text(path, files[index].text);
    }
    _join(path, sizeof(path), root, "binary.dat");
    made = made && filesystem::write(path, _BINARY, sizeof(_BINARY));
    char *big = _pattern(_HUGE_BYTES);
    _join(path, sizeof(path), root, "big.dat");
    made = made && filesystem::write(path, big, _BIG_BYTES);
    _join(path, sizeof(path), root, "huge.dat");
    made = made && filesystem::write(path, big, _HUGE_BYTES);
    free(g_allocator, big, _HUGE_BYTES);
    const char *smudge[] = {"config", "filter.up.smudge", "tr a-z A-Z"};
    const char *clean[] = {"config", "filter.up.clean", "tr A-Z a-z"};
    return made && _git(root, smudge, PYCO_COUNT_OF(smudge)) == 0 && _git(root, clean, PYCO_COUNT_OF(clean)) == 0 && _commit_all(root, "blobs");
}

// Blobs as stored: byte for byte, two at once taken out of order, missing as an answer, an object that is no blob,
// names refused before anything is written, either case, a blob past the bound with the asks behind it answered by a
// new child, a child killed in the middle of an answer and while idle, a cancel and a close in flight, a destroy with
// blobs asked, and a SHA-256 repository.
static void test_blobs(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_blobs_repository(root, sizeof(root)));
    git::repository_t repository = git::open(context, root);
    char text[96], binary[96], empty[96], one[96], big[96], huge[96], tree[96], commit[96];
    CHECK(_object_of(root, "HEAD:file.txt", text, sizeof(text)) && _object_of(root, "HEAD:binary.dat", binary, sizeof(binary)) && _object_of(root, "HEAD:empty.txt", empty, sizeof(empty)));
    CHECK(_object_of(root, "HEAD:one.txt", one, sizeof(one)) && _object_of(root, "HEAD:big.dat", big, sizeof(big)) && _object_of(root, "HEAD:huge.dat", huge, sizeof(huge)));
    CHECK(_object_of(root, "HEAD^{tree}", tree, sizeof(tree)) && _object_of(root, "HEAD", commit, sizeof(commit)));

    git::blob_t blob = {};
    CHECK(_blob_of(context, repository, text, &blob) && !blob.missing && _name_is(blob.object_name, text) && _bytes_are(blob.bytes, "one\n", 4));
    git::close(&blob);
    CHECK(_blob_of(context, repository, binary, &blob) && _bytes_are(blob.bytes, _BINARY, sizeof(_BINARY)));
    git::close(&blob);
    CHECK(_blob_of(context, repository, empty, &blob) && !blob.missing && _bytes_are(blob.bytes, "", 0));
    git::close(&blob);
    CHECK(_blob_of(context, repository, one, &blob) && _bytes_are(blob.bytes, "x", 1));
    git::close(&blob);
    CHECK(_blob_of(context, repository, big, &blob) && _pattern_is(blob.bytes, _BIG_BYTES));
    git::close(&blob);

    // two in flight on one child, taken in the other order
    git::request_t first = git::blob(context, repository, string(text));
    git::request_t second = git::blob(context, repository, string(binary));
    CHECK(git::wait(context, second, 30.0) && git::take(context, second, &blob) && _bytes_are(blob.bytes, _BINARY, sizeof(_BINARY)));
    git::close(&blob);
    CHECK(git::wait(context, first, 30.0) && git::take(context, first, &blob) && _bytes_are(blob.bytes, "one\n", 4));
    git::close(&blob);

    // missing: an answer, error() untouched; an object that is no blob: a failure in words, and the next answered
    relay_error("before");
    CHECK(_blob_of(context, repository, "0123456789abcdef0123456789abcdef01234567", &blob) && blob.missing && _name_is(blob.object_name, "0123456789abcdef0123456789abcdef01234567") && blob.bytes.length == 0);
    CHECK(_same(error(), "before"));
    git::close(&blob);
    CHECK(!_blob_of(context, repository, tree, &blob) && strstr(error(), "is a tree, not a blob") && !blob.bytes.data);
    CHECK(!_blob_of(context, repository, commit, &blob) && strstr(error(), "is a commit, not a blob"));
    CHECK(_blob_of(context, repository, text, &blob) && _bytes_are(blob.bytes, "one\n", 4));
    git::close(&blob);

    // names refused before anything is written: short, long, not hex, a revision, a second command after a newline
    char line[96];
    snprintf(line, sizeof(line), "%.26s\ncontents HEAD", text);
    const char *refused[] = {"HEAD", "0123456789abcdef", "0123456789abcdef0123456789abcdef012345678", "0123456789abcdef0123456789abcdef0123456g", line, ""};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(refused); index++)
    {
        git::request_t asked = git::blob(context, repository, string(refused[index]));
        CHECK(!handle_is_valid(asked.handle) && strstr(error(), "is not an object name of this repository"));
    }
    char upper[96];
    snprintf(upper, sizeof(upper), "%s", text);
    for (char *at = upper; *at; at++)
    {
        *at = *at >= 'a' && *at <= 'f' ? (char)(*at - 'a' + 'A') : *at;
    }
    CHECK(_blob_of(context, repository, upper, &blob) && _bytes_are(blob.bytes, "one\n", 4) && _name_is(blob.object_name, upper));
    git::close(&blob);

    // a cancel in flight: its answer read through and dropped, the next one whole
    git::request_t cancelled = git::blob(context, repository, string(big));
    git::cancel(context, cancelled);
    CHECK(_blob_of(context, repository, text, &blob) && _bytes_are(blob.bytes, "one\n", 4));
    git::close(&blob);

    // the child killed while idle: the next blob starts another
    git::git_context_t *state = git::_context(context);
    process::process_t child = _cat_file(context, repository);
    process::exit_t ending = {};
    CHECK(handle_is_valid(child.handle) && process::signal(state->processes, child, process::signal_t::kill) && process::wait(state->processes, child, 10.0, &ending));
    CHECK(_blob_of(context, repository, binary, &blob) && _bytes_are(blob.bytes, _BINARY, sizeof(_BINARY)));
    git::close(&blob);
    CHECK(_cat_file(context, repository).handle.value != child.handle.value);

    // killed in the middle of an answer: git held back at the bound inside a blob four times it, nothing polled - the
    // request fails in words, and the next blob is answered by a new child
    git::request_t cut = git::blob(context, repository, string(huge));
    child = _cat_file(context, repository);
    float64_t until = now() + 30.0;
    while (process::readable(state->processes, child, process::stream_t::output) < git::_BATCH_OUTPUT_BYTES && now() < until)
    {
        process::wait_output(state->processes, child, 0.5);
    }
    CHECK(process::readable(state->processes, child, process::stream_t::output) == git::_BATCH_OUTPUT_BYTES && !process::exited(state->processes, child));
    CHECK(process::signal(state->processes, child, process::signal_t::kill));
    // killed, it said nothing: the words name the signal, read from an error text that is its zero alone
    CHECK(git::wait(context, cut, 30.0) && !git::take(context, cut, &blob) && strstr(error(), "git cat-file ended before it answered: signal 9") && !blob.bytes.data);
    CHECK(_blob_of(context, repository, text, &blob) && _bytes_are(blob.bytes, "one\n", 4));
    git::close(&blob);

    // the whole of a blob four times the bound, through done() alone as a frame would ask
    git::request_t polled = git::blob(context, repository, string(huge));
    until = now() + 60.0;
    while (!git::done(context, polled) && now() < until)
    {
        thread_sleep(1);
    }
    CHECK(git::take(context, polled, &blob) && _pattern_is(blob.bytes, _HUGE_BYTES));
    git::close(&blob);

    // closed with a blob in flight: failed in words, its child let go
    git::repository_t closing = git::open(context, root);
    git::request_t orphan = git::blob(context, closing, string(huge));
    int32_t closed_pid = process::pid(state->processes, _cat_file(context, closing));
    git::close(context, closing);
    CHECK(git::done(context, orphan) && !git::take(context, orphan, &blob) && strstr(error(), "its repository was closed"));
    until = now() + 10.0;
    while (closed_pid > 0 && kill(closed_pid, 0) == 0 && now() < until)
    {
        thread_sleep(5);
    }
    CHECK(closed_pid > 0 && kill(closed_pid, 0) != 0); // killed and reaped with the repository

    // past the bound: that one fails naming its size, never read; the asks behind it, in their order, answered by a
    // new child
    git::context_t small = git::create({.allocator = g_allocator, .blob_bytes = 1024});
    git::repository_t there = git::open(small, root);
    git::request_t asks[4] = {git::blob(small, there, string(text)), git::blob(small, there, string(big)), git::blob(small, there, string(binary)), git::blob(small, there, string(one))};
    CHECK(git::wait(small, asks[3], 30.0));
    CHECK(git::wait(small, asks[1], 30.0) && !git::take(small, asks[1], &blob) && strstr(error(), "is 3145728 bytes, past blob_bytes (1024)"));
    CHECK(git::take(small, asks[0], &blob) && _bytes_are(blob.bytes, "one\n", 4));
    git::close(&blob);
    CHECK(git::wait(small, asks[2], 30.0) && git::take(small, asks[2], &blob) && _bytes_are(blob.bytes, _BINARY, sizeof(_BINARY)));
    git::close(&blob);
    CHECK(git::take(small, asks[3], &blob) && _bytes_are(blob.bytes, "x", 1));
    git::close(&blob);
    CHECK(!_blob_of(small, there, big, &blob, "big.dat") && strstr(error(), "passes blob_bytes (1024)")); // as checkout writes it, the same bound
    // destroyed with blobs asked and not taken: every one let go, as the leak check says
    git::blob(small, there, string(huge));
    git::blob(small, there, string(text));
    git::destroy(small);

    // a SHA-256 repository: its names are 64 digits, and 40 are refused there
    char wide[PATH_MAX];
    CHECK(_repository("blobs256", wide, sizeof(wide), "sha256"));
    git::repository_t wider = git::open(context, wide);
    char named[96];
    CHECK(_object_of(wide, "HEAD:file.txt", named, sizeof(named)) && strlen(named) == 64);
    CHECK(_blob_of(context, wider, named, &blob) && _bytes_are(blob.bytes, "one\n", 4) && blob.object_name.length == 64 && blob.object_name.data[64] == 0);
    git::close(&blob);
    git::request_t narrow = git::blob(context, wider, string(text));
    CHECK(!handle_is_valid(narrow.handle) && strstr(error(), "64 hexadecimal digits"));
    git::close(context, wider);
    git::close(context, repository);
}

// **A blob as checkout writes it**: an `eol=crlf` attribute's CRLF and a smudge filter's work, against the same
// object as stored; a path with a space; a missing object, in git's words. The smudge is the repository's own driver
// (`up`), so it runs only where the repository is trusted: opened untrusted, its bytes come as stored and `stopped`
// says why; opened trusted, as checkout writes them.
static void test_checkout(git::context_t context)
{
    char root[PATH_MAX];
    _join(root, sizeof(root), g_scratch, "blobs");
    char real[PATH_MAX];
    CHECK(realpath(root, real) != nullptr);
    git::repository_t untrusted = git::open(context, real);
    CHECK(!git::trusted(context, untrusted) && git::stopped(context, untrusted) == git::STOPPED_FILTERS);
    char stored[96];
    CHECK(_object_of(real, "HEAD:s.up", stored, sizeof(stored)));
    git::blob_t as_stored = {};
    CHECK(_blob_of(context, untrusted, stored, &as_stored, "s.up") && _bytes_are(as_stored.bytes, "secret\n", 7)); // the driver neutralised
    git::close(&as_stored);
    git::close(context, untrusted);
    git::repository_t repository = git::open(context, real, nullptr, nullptr, {.trusted = true});
    CHECK(git::trusted(context, repository) && git::stopped(context, repository) == 0);
    char crlf[96], secret[96], spaced[96];
    CHECK(_object_of(real, "HEAD:crlf.txt", crlf, sizeof(crlf)) && _object_of(real, "HEAD:s.up", secret, sizeof(secret)) && _object_of(real, "HEAD:a b.txt", spaced, sizeof(spaced)));
    git::blob_t blob = {};
    CHECK(_blob_of(context, repository, crlf, &blob) && _bytes_are(blob.bytes, "x\ny\n", 4));
    git::close(&blob);
    CHECK(_blob_of(context, repository, crlf, &blob, "crlf.txt") && _bytes_are(blob.bytes, "x\r\ny\r\n", 6) && _name_is(blob.object_name, crlf));
    git::close(&blob);
    CHECK(_blob_of(context, repository, secret, &blob) && _bytes_are(blob.bytes, "secret\n", 7));
    git::close(&blob);
    CHECK(_blob_of(context, repository, secret, &blob, "s.up") && _bytes_are(blob.bytes, "SECRET\n", 7));
    git::close(&blob);
    CHECK(_blob_of(context, repository, spaced, &blob, "a b.txt") && _bytes_are(blob.bytes, "one\ntwo\n", 8));
    git::close(&blob);
    CHECK(!_blob_of(context, repository, "0123456789abcdef0123456789abcdef01234567", &blob, "file.txt") && error()[0] && !blob.bytes.data); // git's words, never parsed
    git::close(context, repository);
}

// An entry asked, waited for and taken: -> true when it was answered.
static bool _entry_of(git::context_t context, git::repository_t repository, string_t revision, string_t path, git::entry_t *entry)
{
    git::request_t asked = revision.length ? git::entry(context, repository, revision, path) : git::index_entry(context, repository, path); // the index's, by its own door
    return git::wait(context, asked, 30.0) && git::take(context, asked, entry);
}

// **What a revision or the index holds at a path**: a file, asked with what a status answered; the index's stage 0
// and a conflict's three stages; nothing; a directory, which only a revision holds; a submodule's commit; a path
// with a wildcard and one starting with ':' read literally; a revision that would be an option; a revision git
// cannot resolve; and the parse on a worker.
static void test_entries(git::context_t context)
{
    char root[PATH_MAX];
    _join(root, sizeof(root), g_scratch, "blobs");
    char real[PATH_MAX];
    CHECK(realpath(root, real) != nullptr);
    git::repository_t repository = git::open(context, real);
    char text[96], star[96], colon[96], directory[96];
    CHECK(_object_of(real, "HEAD:file.txt", text, sizeof(text)) && _object_of(real, "HEAD:d/a*b", star, sizeof(star)) && _object_of(real, "HEAD::colon.txt", colon, sizeof(colon)) && _object_of(real, "HEAD:d", directory, sizeof(directory)));
    git::entry_t entry = {};
    CHECK(_entry_of(context, repository, string("HEAD"), string("file.txt"), &entry) && !entry.missing && !entry.conflicted && entry.modes[0] == 0100644 && _text_is(entry.objects[0], text));
    git::close(&entry);
    CHECK(_entry_of(context, repository, {}, string("file.txt"), &entry) && entry.modes[0] == 0100644 && _text_is(entry.objects[0], text)); // the index
    git::close(&entry);
    CHECK(_entry_of(context, repository, string("HEAD"), string("nothere.txt"), &entry) && entry.missing);
    git::close(&entry);
    CHECK(_entry_of(context, repository, string("HEAD"), string("d"), &entry) && entry.modes[0] == 040000 && _text_is(entry.objects[0], directory));
    git::close(&entry);
    CHECK(_entry_of(context, repository, {}, string("d"), &entry) && entry.missing); // the index holds files, not directories
    git::close(&entry);
    CHECK(_entry_of(context, repository, string("HEAD"), string("d/a*b"), &entry) && _text_is(entry.objects[0], star));
    git::close(&entry);
    CHECK(_entry_of(context, repository, {}, string("d/a*b"), &entry) && _text_is(entry.objects[0], star));
    git::close(&entry);
    CHECK(_entry_of(context, repository, string("HEAD"), string(":colon.txt"), &entry) && !entry.missing && _text_is(entry.objects[0], colon));
    git::close(&entry);
    CHECK(_entry_of(context, repository, {}, string(":colon.txt"), &entry) && !entry.missing && _text_is(entry.objects[0], colon));
    git::close(&entry);
    CHECK(!_entry_of(context, repository, string("-x"), string("file.txt"), &entry) && strstr(error(), "-x")); // a revision named "-x", never an option
    CHECK(!handle_is_valid(git::entry(context, repository, string("HEAD"), {}).handle) && strstr(error(), "no path"));

    // asked with what a status answered, as it is
    char changes[PATH_MAX];
    _join(changes, sizeof(changes), g_scratch, "changes");
    CHECK(realpath(changes, real) != nullptr);
    git::repository_t changed = git::open(context, real);
    git::status_t status = {};
    CHECK(_status_of(context, real, &status));
    const git::status_entry_t *file = _entry(status, "file.txt");
    CHECK(file && _entry_of(context, changed, status.commit, file->path, &entry) && entry.objects[0].length == 40);
    CHECK(file && entry.objects[0].length == file->objects[0].length && memcmp(entry.objects[0].data, file->objects[0].data, 40) == 0); // HEAD's, as status said
    git::close(&entry);
    git::close(&status);
    git::close(context, changed);

    // a conflict's three stages, as status says them
    char conflict[PATH_MAX];
    _join(conflict, sizeof(conflict), g_scratch, "conflict");
    CHECK(realpath(conflict, real) != nullptr);
    git::repository_t conflicted = git::open(context, real);
    CHECK(_status_of(context, real, &status));
    file = _entry(status, "file.txt");
    CHECK(file && _entry_of(context, conflicted, {}, string("file.txt"), &entry) && entry.conflicted && entry.modes[0] == 0100644 && entry.modes[1] == 0100644 && entry.modes[2] == 0100755);
    for (uint32_t stage = 0; file && stage < 3; stage++)
    {
        CHECK(entry.objects[stage].length == 40 && memcmp(entry.objects[stage].data, file->objects[stage].data, 40) == 0);
    }
    git::close(&entry);
    git::close(&status);
    git::close(context, conflicted);

    // a submodule's entry is its commit, which the superproject's objects do not hold: its blob is missing. Its own
    // fixture, whose commit no other holds - every fixture's first commit is the same object (the same file, message,
    // identities and dates), and the first fixture's submodule's would be found in its superproject as a commit
    char source[PATH_MAX];
    CHECK(_repository("gitlink-source", source, sizeof(source)));
    char path[PATH_MAX];
    _join(path, sizeof(path), source, "file.txt");
    CHECK(filesystem::write_text(path, "its own\n") && _commit_all(source, "its own"));
    char super[PATH_MAX];
    CHECK(_repository("gitlink-super", super, sizeof(super)));
    const char *add[] = {"-c", "protocol.file.allow=always", "submodule", "add", "-q", source, "inner"};
    CHECK(_git(super, add, PYCO_COUNT_OF(add)) == 0 && _commit_all(super, "inner"));
    char inner_commit[96];
    CHECK(_object_of(source, "HEAD", inner_commit, sizeof(inner_commit)));
    git::repository_t superproject = git::open(context, super);
    CHECK(_entry_of(context, superproject, string("HEAD"), string("inner"), &entry) && entry.modes[0] == 0160000 && _text_is(entry.objects[0], inner_commit));
    git::close(&entry);
    git::blob_t blob = {};
    CHECK(_blob_of(context, superproject, inner_commit, &blob) && blob.missing);
    git::close(&blob);
    git::close(context, superproject);

    // HEAD before the first commit: nothing there, an answer (the whole of it is unborn_head's)
    char fresh[PATH_MAX];
    _join(fresh, sizeof(fresh), g_scratch, "fresh");
    CHECK(realpath(fresh, real) != nullptr);
    git::repository_t empty = git::open(context, real);
    CHECK(_entry_of(context, empty, string("HEAD"), string("file.txt"), &entry) && entry.missing);
    git::close(&entry);
    git::close(context, empty);

    // parsed on a worker of the jobs context the description names
    jobs::context_t workers = jobs::create({.worker_count = 2, .name = "git-tests", .allocator = g_allocator});
    git::context_t parsing = git::create({.allocator = g_allocator, .jobs = workers});
    _join(root, sizeof(root), g_scratch, "blobs");
    CHECK(realpath(root, real) != nullptr);
    git::repository_t there = git::open(parsing, real);
    CHECK(_entry_of(parsing, there, string("HEAD"), string("file.txt"), &entry) && _text_is(entry.objects[0], text));
    git::close(&entry);
    git::destroy(parsing);
    jobs::destroy(workers);
    git::close(context, repository);
}

// The real git's version line and absolute path, for a stand-in to answer `version` with and to hand the rest to.
static bool _real_git(char *path, size_t path_capacity, char *version, size_t version_capacity)
{
    int32_t found_error = 0;
    char *found = process::find_program(g_allocator, "git", &found_error);
    if (!found)
    {
        return false;
    }
    snprintf(path, path_capacity, "%s", found);
    free(g_allocator, found, strlen(found) + 1);
    const char *asked[] = {"version"};
    return _git(g_scratch, asked, PYCO_COUNT_OF(asked), version, version_capacity) == 0 && version[0];
}

// **A git whose cat-file stalls on a flag**: `version` answered at once by the stand-in itself, every
// other command handed to the real git - and `cat-file --batch-command`'s lines passed through to it one by one until
// `flag` exists. Then the reader writes its pid and becomes a sleeper holding cat-file's input open: cat-file has
// nothing more to answer, and says nothing.
static void _stalling_git(const char *path, const char *flag, const char *pid_file)
{
    char real[PATH_MAX];
    char version[128];
    CHECK(_real_git(real, sizeof(real), version, sizeof(version)));
    char text[PATH_MAX * 4 + 512];
    snprintf(text, sizeof(text),
             "#!/bin/sh\n"
             "if [ \"$1\" = version ]; then echo '%s'; exit 0; fi\n"
             "case \" $* \" in *\" --batch-command \"*) ;; *) exec '%s' \"$@\";; esac\n"
             "while IFS= read -r line; do\n"
             "  if [ -f '%s' ]; then exec sh -c 'echo $$ > \"$0\"; exec sleep 100' '%s'; fi\n"
             "  printf '%%s\\n' \"$line\"\n"
             "done | '%s' \"$@\"\n",
             version, real, flag, pid_file, real);
    _script(path, text);
}

// The flag a stalling git reads: set, or gone.
static void _stall(const char *flag, bool stalls)
{
    if (stalls)
    {
        CHECK(filesystem::write_text(flag, "stall\n"));
    }
    else
    {
        filesystem::remove(flag);
    }
}

// The sleeper, gone within ten seconds: killed with the cat-file's group.
static bool _sleeper_gone(const char *pid_file)
{
    size_t length = 0;
    char *written = filesystem::read_text(g_allocator, pid_file, &length);
    int32_t sleeper = written ? atoi(written) : 0;
    if (written)
    {
        free(g_allocator, written, length + 1);
    }
    filesystem::remove(pid_file);
    float64_t until = now() + 10.0;
    while (sleeper > 0 && kill(sleeper, 0) == 0 && now() < until)
    {
        thread_sleep(5);
    }
    return sleeper > 0 && kill(sleeper, 0) != 0;
}

// **A cat-file that stalls, driven** (by a stand-in git, since a lazy fetch now starts nothing): a
// cat-file whose input is held and which says nothing. Under a context's command_seconds of 2 s the child is killed by
// its stall limit and the blob fails in the stall's words, the sleeper with its group. Twice: as the first ask of a new
// child (the limit armed at its start), and as an ask written to a child running and idle (armed at the ask). The flag
// removed, the next ask starts a new child and answers. And the limit is cleared once nothing is asked: a child idle
// past it lives on and answers again.
static void test_blob_stall()
{
    char root[PATH_MAX];
    _join(root, sizeof(root), g_scratch, "blobs");
    char real[PATH_MAX];
    CHECK(realpath(root, real) != nullptr);
    char text[96], crlf[96];
    CHECK(_object_of(real, "HEAD:file.txt", text, sizeof(text)) && _object_of(real, "HEAD:crlf.txt", crlf, sizeof(crlf)));
    char flag[PATH_MAX];
    _join(flag, sizeof(flag), g_scratch, "cat-file-stalls");
    char pid_file[PATH_MAX];
    _join(pid_file, sizeof(pid_file), g_scratch, "cat-file-sleeper.pid");
    char stalling[PATH_MAX];
    _join(stalling, sizeof(stalling), g_scratch, "stalling-git");
    _stalling_git(stalling, flag, pid_file);
    _stall(flag, false);

    git::context_t slow = git::create({.allocator = g_allocator, .program = stalling, .command_seconds = 2.0});
    CHECK(git::is_valid(slow));
    git::repository_t repository = git::open(slow, real);
    git::blob_t blob = {};
    // the first ask of a new child
    _stall(flag, true);
    float64_t began = now();
    CHECK(!_blob_of(slow, repository, text, &blob) && strstr(error(), "said nothing for command_seconds (2 s) while asked") && now() - began >= 2.0 && now() - began < 15.0);
    CHECK(_sleeper_gone(pid_file));
    // the flag gone: a new child answers; then stalling again, asked of that child, running and idle
    _stall(flag, false);
    CHECK(_blob_of(slow, repository, text, &blob) && _bytes_are(blob.bytes, "one\n", 4));
    git::close(&blob);
    process::process_t running = _cat_file(slow, repository);
    _stall(flag, true);
    git::request_t asked = git::blob(slow, repository, string(crlf));
    CHECK(_cat_file(slow, repository).handle.value == running.handle.value); // written to the child that was there
    began = now();
    CHECK(git::wait(slow, asked, 30.0) && !git::take(slow, asked, &blob) && strstr(error(), "said nothing for command_seconds (2 s) while asked") && now() - began >= 1.9 && now() - began < 15.0);
    CHECK(_sleeper_gone(pid_file));
    _stall(flag, false);
    CHECK(_blob_of(slow, repository, crlf, &blob) && _bytes_are(blob.bytes, "x\ny\n", 4)); // asked raw: as stored
    git::close(&blob);
    git::close(slow, repository);

    // idle past the limit, nothing asked: the same child, alive, answers again
    repository = git::open(slow, real);
    CHECK(_blob_of(slow, repository, text, &blob) && _bytes_are(blob.bytes, "one\n", 4));
    git::close(&blob);
    process::process_t child = _cat_file(slow, repository);
    int32_t pid = process::pid(git::_context(slow)->processes, child);
    thread_sleep(2500);
    CHECK(pid > 0 && kill(pid, 0) == 0 && !process::exited(git::_context(slow)->processes, child));
    CHECK(_blob_of(slow, repository, text, &blob) && _bytes_are(blob.bytes, "one\n", 4) && _cat_file(slow, repository).handle.value == child.handle.value);
    git::close(&blob);
    git::close(slow, repository);
    git::destroy(slow);
}

// **A view is its length, never a terminator**: what an answer holds is asked with as it is - a view into status's
// text, followed by more text - so every argument here is cut from a longer string, and answered as its own length
// says: a revision, a path, a path-form blob's path and name, a raw blob's name.
static void test_views(git::context_t context)
{
    char root[PATH_MAX];
    _join(root, sizeof(root), g_scratch, "blobs");
    char real[PATH_MAX];
    CHECK(realpath(root, real) != nullptr);
    git::repository_t repository = git::open(context, real);
    char spaced[96], crlf[96], text[96];
    CHECK(_object_of(real, "HEAD:a b.txt", spaced, sizeof(spaced)) && _object_of(real, "HEAD:crlf.txt", crlf, sizeof(crlf)) && _object_of(real, "HEAD:file.txt", text, sizeof(text)));
    git::entry_t entry = {};
    CHECK(_entry_of(context, repository, {"HEADxyz", 4}, {"a b.txtXYZ", 7}, &entry) && !entry.missing && _text_is(entry.objects[0], spaced));
    git::close(&entry);
    CHECK(_entry_of(context, repository, {}, {"a b.txtXYZ", 7}, &entry) && !entry.missing && _text_is(entry.objects[0], spaced));
    git::close(&entry);

    char longer[128];
    snprintf(longer, sizeof(longer), "%s0123456789", crlf); // fifty hexadecimal digits, the name the first forty
    git::blob_t blob = {};
    git::request_t asked = git::blob(context, repository, {longer, 40}, {"crlf.txtXYZ", 8});
    CHECK(git::wait(context, asked, 30.0) && git::take(context, asked, &blob) && _bytes_are(blob.bytes, "x\r\ny\r\n", 6) && _name_is(blob.object_name, crlf));
    git::close(&blob);
    snprintf(longer, sizeof(longer), "%s0123456789", text);
    asked = git::blob(context, repository, {longer, 40});
    CHECK(git::wait(context, asked, 30.0) && git::take(context, asked, &blob) && _bytes_are(blob.bytes, "one\n", 4) && _name_is(blob.object_name, text));
    git::close(&blob);
    git::close(context, repository);
}

// ---- changes and the gutter, through git ----

// Changes asked, waited for and taken: -> true when they were answered.
static bool _changes_of(git::context_t context, git::repository_t repository, string_t from, string_t to, git::changes_t *changes, string_t path = {})
{
    git::request_t asked = git::changes(context, repository, from, to, path);
    return git::wait(context, asked, 30.0) && git::take(context, asked, changes);
}

// The change at `path` in a list, or null.
static const git::change_entry_t *_change_at(const git::changes_t &changes, const char *path)
{
    for (uint32_t index = 0; index < changes.entry_count; index++)
    {
        if (_text_is(changes.entries[index].path, path))
        {
            return &changes.entries[index];
        }
    }
    return nullptr;
}

// Forty numbered lines of `name`'s own - or of `as`, for a file moved that keeps its lines - so two files are never
// alike by accident.
static bool _write_lines(const char *root, const char *name, const char *tail = "", const char *as = nullptr)
{
    char path[PATH_MAX];
    _join(path, sizeof(path), root, name);
    char text[2048];
    size_t at = 0;
    for (uint32_t line = 1; line <= 40; line++)
    {
        at += (size_t)snprintf(text + at, sizeof(text) - at, "%s line %u\n", as ? as : name, line);
    }
    snprintf(text + at, sizeof(text) - at, "%s", tail);
    return filesystem::write_text(path, text);
}

// **What differs between two revisions, and a revision and the index**: a change, an addition and a deletion with
// their absent sides, a rename exact and close with its score, a file become a link, a path in a directory and one
// starting with ':' asked for literally; staged changes and a staged rename against the index; a revision "-x" never
// an option; diff.renameLimit=1 in the repository's configuration - first shown to turn plain git's close rename
// into an addition and a deletion - leaving the library's rename found; and the parse on a worker.
// **The graph's lanes** (no git): synthetic commit lists, newest first - a straight line, a branch and its merge, two
// children meeting, a root in the middle, an octopus of three, seventy heads past GRAPH_COLUMNS (cut, then a tip), two
// pages equal to one, and the refusals with nothing written and the state as it was.
struct _graph_fixture_t
{
    char names[200][41];
    string_t parents[200][3];
    git::log_commit_t commits[200];
    uint32_t count;
};

static string_t _graph_named(_graph_fixture_t *fixture, uint32_t number)
{
    snprintf(fixture->names[number], sizeof(fixture->names[number]), "%040x", number);
    return {fixture->names[number], 40};
}

static void _graph_commit(_graph_fixture_t *fixture, uint32_t number, uint32_t parent_count = 0, uint32_t first = 0, uint32_t second = 0, uint32_t third = 0)
{
    uint32_t at = fixture->count++;
    git::log_commit_t &commit = fixture->commits[at];
    commit = {};
    commit.object_name = _graph_named(fixture, number);
    const uint32_t numbers[3] = {first, second, third};
    for (uint32_t parent = 0; parent < parent_count; parent++)
    {
        fixture->parents[at][parent] = _graph_named(fixture, numbers[parent]);
    }
    commit.parents = fixture->parents[at];
    commit.parent_count = parent_count;
}

// Every row's bits within its lanes: what ends or passes was open above, what its parents take is open below.
static bool _graph_bits_held(const git::graph_row_t *rows, uint32_t count)
{
    for (uint32_t index = 0; index < count; index++)
    {
        const git::graph_row_t &row = rows[index];
        if ((row.into & ~row.above) || (row.through & ~row.above) || (row.parents & ~row.below) || (row.through & row.into))
        {
            return false;
        }
    }
    return true;
}

static void test_graph_rules()
{
    static _graph_fixture_t fixture; // a few tens of kilobytes: off the stack
    git::graph_row_t rows[200];
    git::graph_state_t state = {};

    // 1. A straight line: one lane.
    fixture = {};
    _graph_commit(&fixture, 3, 1, 2);
    _graph_commit(&fixture, 2, 1, 1);
    _graph_commit(&fixture, 1);
    state = {};
    CHECK(git::graph_rows(fixture.commits, fixture.count, 40, &state, rows, 200));
    CHECK(rows[0].tip && rows[0].column == 0 && rows[0].parents == 1 && rows[0].below == 1);
    CHECK(!rows[1].tip && rows[1].column == 0 && rows[1].into == 1 && rows[1].through == 0 && rows[1].parents == 1);
    CHECK(rows[2].column == 0 && rows[2].into == 1 && rows[2].parents == 0 && rows[2].below == 0 && state.lane_count == 0);

    // 2. A branch and its merge: the merge opens a second lane, which joins back at the fork.
    fixture = {};
    _graph_commit(&fixture, 4, 2, 3, 2);
    _graph_commit(&fixture, 3, 1, 1);
    _graph_commit(&fixture, 2, 1, 1);
    _graph_commit(&fixture, 1);
    state = {};
    CHECK(git::graph_rows(fixture.commits, fixture.count, 40, &state, rows, 200) && _graph_bits_held(rows, fixture.count));
    CHECK(rows[0].column == 0 && rows[0].parents == 0b11 && rows[0].below == 0b11);
    CHECK(rows[1].column == 0 && rows[1].into == 0b01 && rows[1].through == 0b10 && rows[1].parents == 0b01);
    CHECK(rows[2].column == 1 && rows[2].into == 0b10 && rows[2].parents == 0b01 && rows[2].below == 0b01); // its edge joins lane 0, which waits for 1
    CHECK(rows[3].column == 0 && rows[3].into == 0b01 && rows[3].below == 0 && state.lane_count == 0);

    // 3. Two children of one commit, no merge: the second's edge meets the first's lane at once, its own lane dropped.
    fixture = {};
    _graph_commit(&fixture, 3, 1, 1);
    _graph_commit(&fixture, 2, 1, 1);
    _graph_commit(&fixture, 1);
    state = {};
    CHECK(git::graph_rows(fixture.commits, fixture.count, 40, &state, rows, 200) && _graph_bits_held(rows, fixture.count));
    CHECK(rows[1].tip && rows[1].column == 1 && rows[1].parents == 0b01 && rows[1].below == 0b01);
    CHECK(rows[2].into == 0b01 && rows[2].column == 0);

    // 4. A root in the middle: its lane freed, the next head starting again at the left.
    fixture = {};
    _graph_commit(&fixture, 5, 1, 4);
    _graph_commit(&fixture, 4);
    _graph_commit(&fixture, 3, 1, 2);
    _graph_commit(&fixture, 2);
    state = {};
    CHECK(git::graph_rows(fixture.commits, fixture.count, 40, &state, rows, 200) && _graph_bits_held(rows, fixture.count));
    CHECK(rows[1].below == 0 && rows[2].tip && rows[2].column == 0 && rows[3].into == 0b01 && state.lane_count == 0);

    // 5. An octopus of three: three lanes below it, each ended by its parent, the graph narrowing back.
    fixture = {};
    _graph_commit(&fixture, 9, 3, 8, 7, 6);
    _graph_commit(&fixture, 8);
    _graph_commit(&fixture, 7);
    _graph_commit(&fixture, 6);
    state = {};
    CHECK(git::graph_rows(fixture.commits, fixture.count, 40, &state, rows, 200) && _graph_bits_held(rows, fixture.count));
    CHECK(rows[0].parents == 0b111 && rows[0].below == 0b111);
    CHECK(rows[1].column == 0 && rows[1].below == 0b110 && rows[2].column == 1 && rows[2].below == 0b100 && rows[3].column == 2 && rows[3].below == 0);

    // 6. Seventy heads, each with a parent of its own: sixty-four lanes, then the heads past the edge and their parents'
    //    edges cut; those parents come later as tips. No bit past the lanes in use.
    fixture = {};
    for (uint32_t head = 1; head <= 70; head++)
    {
        _graph_commit(&fixture, head, 1, 100 + head);
    }
    for (uint32_t parent = 101; parent <= 170; parent++)
    {
        _graph_commit(&fixture, parent);
    }
    state = {};
    CHECK(git::graph_rows(fixture.commits, fixture.count, 40, &state, rows, 200) && _graph_bits_held(rows, fixture.count));
    CHECK(rows[63].column == 63 && !rows[63].cut && rows[63].below == ~0ull);
    CHECK(rows[64].tip && rows[64].column == git::GRAPH_COLUMNS && rows[64].cut && rows[64].parents == 0 && rows[69].cut);
    CHECK(!rows[70].tip && rows[70].into == 1 && rows[133].into == (1ull << 63));             // 101 and 164 end their heads' lanes
    CHECK(rows[134].tip && rows[134].column == 0 && !rows[134].cut && state.lane_count == 0); // 165, its head's edge cut: a tip

    // 7. Two pages equal to one: a merge history split mid-branch, the state carried between them.
    fixture = {};
    _graph_commit(&fixture, 9, 3, 8, 7, 6);
    _graph_commit(&fixture, 8, 2, 5, 4);
    _graph_commit(&fixture, 7, 1, 5);
    _graph_commit(&fixture, 6, 1, 4);
    _graph_commit(&fixture, 5, 1, 3);
    _graph_commit(&fixture, 4, 1, 3);
    _graph_commit(&fixture, 3);
    git::graph_row_t whole[16];
    git::graph_row_t paged[16];
    git::graph_state_t once = {};
    git::graph_state_t twice = {};
    CHECK(git::graph_rows(fixture.commits, fixture.count, 40, &once, whole, 16) && _graph_bits_held(whole, fixture.count));
    CHECK(git::graph_rows(fixture.commits, 3, 40, &twice, paged, 16));
    git::graph_state_t carried = twice; // a value: copied, then compared
    CHECK(memcmp(&carried, &twice, sizeof(carried)) == 0);
    CHECK(git::graph_rows(fixture.commits + 3, fixture.count - 3, 40, &twice, paged + 3, 13));
    CHECK(memcmp(whole, paged, sizeof(git::graph_row_t) * fixture.count) == 0 && memcmp(&once, &twice, sizeof(once)) == 0);

    // 8. Refused, nothing written and the state as it was: a capacity below the count, a parent not hex, a bad length.
    git::graph_state_t before = twice;
    git::graph_row_t sentinel = {};
    sentinel.column = 12345;
    paged[0] = sentinel;
    CHECK(!git::graph_rows(fixture.commits, fixture.count, 40, &twice, paged, fixture.count - 1) && strstr(error(), "all or none"));
    fixture.parents[1][0] = string("zz00000000000000000000000000000000000000");
    CHECK(!git::graph_rows(fixture.commits, fixture.count, 40, &twice, paged, 16) && strstr(error(), "not hex"));
    CHECK(!git::graph_rows(fixture.commits, fixture.count, 41, &twice, paged, 16) && strstr(error(), "name length"));
    CHECK(paged[0].column == 12345 && memcmp(&before, &twice, sizeof(before)) == 0);

    // 9. An octopus whose parents past LOG_PARENTS_MAXIMUM the log let go (history's reader): its row is cut over the
    // parents it kept, and a parent it lost comes later as a tip of its own, no lane waiting for it.
    fixture = {};
    _graph_commit(&fixture, 5, 2, 2, 3);
    fixture.commits[0].cut = git::LOG_CUT_PARENTS;
    _graph_commit(&fixture, 4, 1, 2); // the parent the octopus lost, reached by another child
    _graph_commit(&fixture, 3);
    _graph_commit(&fixture, 2);
    state = {};
    CHECK(git::graph_rows(fixture.commits, fixture.count, 40, &state, rows, 200) && _graph_bits_held(rows, fixture.count));
    CHECK(rows[0].cut && rows[0].parents == 0b11 && !rows[1].cut && rows[1].tip && rows[1].column == 2 && !rows[2].cut && !rows[3].cut);
}

// **diff --numstat -z's records, read strictly** (no git): a file's counts, a binary's dashes, a rename's three
// pieces, a count past nine digits, a dash beside a number, a record cut short, and past LINE_COUNTS_MAXIMUM `more`.
static bool _line_counts_of(const char *bytes, uint32_t length, git::line_counts_t *counts, char *words, size_t capacity)
{
    char *text = (char *)allocate(g_allocator, (size_t)length + 1, 1);
    memcpy(text, bytes, length);
    text[length] = 0;
    bool parsed = git::_line_counts_parse(g_allocator, text, length, counts, words, capacity);
    if (!parsed)
    {
        free(g_allocator, text, (size_t)length + 1);
    }
    return parsed;
}

// **A conflict marker size by git's rule** (`_marker_size_of`) and **check-attr's records checked against the ask**
// (`_marker_sizes_parse`): unspecified, set and unset, a number, a sign, digits with what follows them, 0 and below, the
// cap and past it, a number past every integer; then a record for a path not asked, too few, too many, another
// attribute, a cut record - each refused whole - and a value's control bytes escaped and cut.
static bool _marker_of(const char *value, git::marker_size_kind_t kind, uint32_t size)
{
    uint32_t found = 99;
    return git::_marker_size_of(string(value), &found) == kind && found == size;
}

static bool _markers_of(const char *bytes, uint32_t length, const char *asked, uint32_t asked_length, uint32_t asked_count, git::marker_sizes_t *sizes, char *words, size_t capacity)
{
    char *text = (char *)allocate(g_allocator, (size_t)length + 1, 1);
    memcpy(text, bytes, length);
    text[length] = 0;
    bool parsed = git::_marker_sizes_parse(g_allocator, text, length, {asked, asked_length}, asked_count, sizes, words, capacity);
    if (!parsed)
    {
        free(g_allocator, text, (size_t)length + 1);
    }
    return parsed;
}

static void test_marker_sizes_rules()
{
    using kind_t = git::marker_size_kind_t;
    CHECK(_marker_of("unspecified", kind_t::unspecified, 7));
    CHECK(_marker_of("set", kind_t::not_a_size, 7) && _marker_of("unset", kind_t::not_a_size, 7) && _marker_of("abc", kind_t::not_a_size, 7) && _marker_of("", kind_t::not_a_size, 7));
    CHECK(_marker_of("9", kind_t::sized, 9) && _marker_of("+12x", kind_t::sized, 12) && _marker_of(" 8", kind_t::sized, 8) && _marker_of("64", kind_t::sized, 64));
    CHECK(_marker_of("0", kind_t::not_a_size, 7) && _marker_of("-3", kind_t::not_a_size, 7) && _marker_of("-99999999999999999999", kind_t::not_a_size, 7));
    CHECK(_marker_of("65", kind_t::too_large, 0) && _marker_of("99999999999999999999999", kind_t::too_large, 0) && _marker_of("1000000000", kind_t::too_large, 0));

    git::marker_sizes_t sizes = {};
    char words[256];
    const char asked[] = "a.md\0b.txt";
    const char records[] = "a.md\0conflict-marker-size\0009\0b.txt\0conflict-marker-size\0unspecified\0";
    CHECK(_markers_of(records, sizeof(records) - 1, asked, sizeof(asked) - 1, 2, &sizes, words, sizeof(words)) && sizes.size_count == 2);
    CHECK(sizes.size_count == 2 && _text_is(sizes.sizes[0].path, "a.md") && sizes.sizes[0].kind == kind_t::sized && sizes.sizes[0].size == 9 && strcmp(sizes.sizes[0].value, "9") == 0);
    CHECK(sizes.size_count == 2 && sizes.sizes[1].kind == kind_t::unspecified && sizes.sizes[1].size == 7 && !sizes.sizes[1].value_cut);
    git::close(&sizes);
    // a record for a path not asked, or out of order: refused whole, never indexed with
    const char swapped[] = "b.txt\0conflict-marker-size\0009\0a.md\0conflict-marker-size\0unspecified\0";
    CHECK(!_markers_of(swapped, sizeof(swapped) - 1, asked, sizeof(asked) - 1, 2, &sizes, words, sizeof(words)) && strstr(words, "not the path asked") && !sizes.sizes);
    // fewer records than paths, more, another attribute, a record cut short
    const char one[] = "a.md\0conflict-marker-size\0009\0";
    CHECK(!_markers_of(one, sizeof(one) - 1, asked, sizeof(asked) - 1, 2, &sizes, words, sizeof(words)) && strstr(words, "fewer records"));
    CHECK(!_markers_of(records, sizeof(records) - 1, "a.md", 4, 1, &sizes, words, sizeof(words)) && strstr(words, "more records"));
    const char other[] = "a.md\0text\0set\0";
    CHECK(!_markers_of(other, sizeof(other) - 1, "a.md", 4, 1, &sizes, words, sizeof(words)) && strstr(words, "not conflict-marker-size"));
    const char cut[] = "a.md\0conflict-marker-size\0009";
    CHECK(!_markers_of(cut, sizeof(cut) - 1, "a.md", 4, 1, &sizes, words, sizeof(words)) && strstr(words, "not ended"));
    // a stranger's value: its control bytes escaped, a backslash doubled, cut at MARKER_SIZE_VALUE_BYTES
    const char strange[] = "a.md\0conflict-marker-size\0\x1b[31m\\0123456789012345678901234567890123456789\0";
    CHECK(_markers_of(strange, sizeof(strange) - 1, "a.md", 4, 1, &sizes, words, sizeof(words)) && sizes.size_count == 1);
    CHECK(sizes.size_count == 1 && sizes.sizes[0].kind == kind_t::not_a_size && sizes.sizes[0].value_cut && !strchr(sizes.sizes[0].value, '\x1b') && strncmp(sizes.sizes[0].value, "\\x1b[31m\\\\0123", 14) == 0);
    git::close(&sizes);
}

static void test_line_counts_rules()
{
    git::line_counts_t counts = {};
    char words[256];
    const char records[] = "3\t1\ta.txt\0-\t-\timage.png\0"
                           "2\t0\t\0old name.txt\0new name.txt\0";
    CHECK(_line_counts_of(records, sizeof(records) - 1, &counts, words, sizeof(words)) && counts.file_count == 3 && !counts.more);
    CHECK(counts.file_count == 3 && _text_is(counts.files[0].path, "a.txt") && counts.files[0].added == 3 && counts.files[0].removed == 1 && !counts.files[0].binary && !counts.files[0].original_path.length);
    CHECK(counts.file_count == 3 && counts.files[1].binary && counts.files[1].added == 0 && counts.files[1].removed == 0);
    CHECK(counts.file_count == 3 && _text_is(counts.files[2].original_path, "old name.txt") && _text_is(counts.files[2].path, "new name.txt") && counts.files[2].added == 2);
    git::close(&counts);
    CHECK(_line_counts_of("", 0, &counts, words, sizeof(words)) && counts.file_count == 0);
    git::close(&counts);
    const char *const bad[] = {"1234567890\t1\ta\0", "-\t1\ta\0", "1\ta\0", "x\t1\ta\0", "1\t1\t\0only\0"};
    const uint32_t bad_lengths[] = {15, 6, 4, 6, 10};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(bad); index++)
    {
        CHECK(!_line_counts_of(bad[index], bad_lengths[index], &counts, words, sizeof(words)) && strstr(words, "numstat") && counts.file_count == 0);
    }
    CHECK(!_line_counts_of("1\t1\ta", 5, &counts, words, sizeof(words)) && strstr(words, "cut short"));
    // past LINE_COUNTS_MAXIMUM: the first kept, `more`
    uint32_t many = git::LINE_COUNTS_MAXIMUM + 2;
    uint32_t bytes = many * 16;
    char *lots = (char *)allocate(g_allocator, bytes, 1);
    uint32_t at = 0;
    for (uint32_t index = 0; index < many; index++)
    {
        at += (uint32_t)snprintf(lots + at, bytes - at, "1\t0\tf%u", index) + 1; // its NUL from snprintf ends the record
    }
    CHECK(_line_counts_of(lots, at, &counts, words, sizeof(words)) && counts.file_count == git::LINE_COUNTS_MAXIMUM && counts.more && _text_is(counts.files[0].path, "f0"));
    git::close(&counts);
    free(g_allocator, lots, bytes);
}

// **Line counts through git**: the unstaged side and the staged side - a file's added and removed lines, a binary, a
// rename paired - a path keeping it to one file, two revisions, an unborn HEAD's staged side, and the refusals; a
// revision beginning with `-` never read as an option (`--output` first shown writing its file).
static bool _line_counted(git::context_t context, git::request_t asked, git::line_counts_t *counts)
{
    *counts = {};
    return handle_is_valid(asked.handle) && git::wait(context, asked, 60.0) && git::take(context, asked, counts);
}

static const git::line_count_t *_counted(const git::line_counts_t &counts, const char *path)
{
    for (uint32_t index = 0; index < counts.file_count; index++)
    {
        if (_text_is(counts.files[index].path, path))
        {
            return &counts.files[index];
        }
    }
    return nullptr;
}

static void test_line_counts(git::context_t context)
{
    char root[PATH_MAX];
    char path[PATH_MAX];
    CHECK(_repository("line-counts", root, sizeof(root)));
    _join(path, sizeof(path), root, "a.txt");
    CHECK(filesystem::write_text(path, "one\ntwo\nthree\n"));
    _join(path, sizeof(path), root, "moved.txt");
    CHECK(filesystem::write_text(path, "alpha\nbeta\ngamma\ndelta\nepsilon\n") && _commit_all(root, "second"));
    char before[96];
    CHECK(_object_of(root, "HEAD", before, sizeof(before)));
    git::repository_t repository = git::open(context, root);
    git::line_counts_t counts = {};

    // Unstaged: a.txt two lines added, one removed.
    _join(path, sizeof(path), root, "a.txt");
    CHECK(filesystem::write_text(path, "one\nTWO\nthree\nfour\n"));
    CHECK(_line_counted(context, git::line_counts(context, repository, git::side_t::unstaged), &counts) && counts.file_count == 1);
    const git::line_count_t *file = _counted(counts, "a.txt");
    CHECK(file && file->added == 2 && file->removed == 1 && !file->binary);
    git::close(&counts);
    // Staged: that, a binary, and a rename with one line changed - paired.
    const unsigned char png[] = {0x89, 'P', 'N', 'G', 0, 1, 2, 3, 0, 9};
    _join(path, sizeof(path), root, "image.png");
    CHECK(filesystem::write(path, png, sizeof(png)));
    const char *move[] = {"mv", "moved.txt", "renamed.txt"};
    CHECK(_git(root, move, PYCO_COUNT_OF(move)) == 0);
    _join(path, sizeof(path), root, "renamed.txt");
    CHECK(filesystem::write_text(path, "alpha\nbeta\nGAMMA\ndelta\nepsilon\n"));
    const char *add_all[] = {"add", "-A"};
    CHECK(_git(root, add_all, PYCO_COUNT_OF(add_all)) == 0);
    CHECK(_line_counted(context, git::line_counts(context, repository, git::side_t::staged), &counts) && counts.file_count == 3 && !counts.more);
    file = _counted(counts, "image.png");
    CHECK(file && file->binary && file->added == 0 && file->removed == 0);
    file = _counted(counts, "renamed.txt");
    CHECK(file && _text_is(file->original_path, "moved.txt") && file->added == 1 && file->removed == 1);
    git::close(&counts);
    // A path: that file alone.
    CHECK(_line_counted(context, git::line_counts(context, repository, git::side_t::staged, string("a.txt")), &counts) && counts.file_count == 1 && _counted(counts, "a.txt"));
    git::close(&counts);
    // Two revisions: the commit made of them - both object names, the history's rule.
    CHECK(_commit_all(root, "third"));
    char third[96];
    CHECK(_object_of(root, "HEAD", third, sizeof(third)));
    CHECK(_line_counted(context, git::line_counts_between(context, repository, string(before), string(third)), &counts) && counts.file_count == 3 && _counted(counts, "renamed.txt"));
    git::close(&counts);
    // A root commit's counts: an empty `from`, the empty tree - the repository's first commit, its one file added
    char root_commit[96];
    CHECK(_object_of(root, ":/^first", root_commit, sizeof(root_commit))); // _repository's own root commit: file.txt, "one"
    CHECK(_line_counted(context, git::line_counts_between(context, repository, {}, string(root_commit)), &counts) && counts.file_count == 1 && !counts.more);
    file = _counted(counts, "file.txt");
    CHECK(file && file->added == 1 && file->removed == 0 && !file->binary);
    git::close(&counts);
    // A revision beginning with `-` is never an option: git's own diff-tree writes `--output`'s file (first shown);
    // the library refuses it before git runs, as no object name, the file never written.
    char output[PATH_MAX];
    _join(output, sizeof(output), g_scratch, "line-counts-output");
    char option[PATH_MAX + 16];
    snprintf(option, sizeof(option), "--output=%s", output);
    const char *write_it[] = {"diff-tree", "-r", "--numstat", option, before, "HEAD"};
    CHECK(_git(root, write_it, PYCO_COUNT_OF(write_it)) == 0 && filesystem::exists(output));
    filesystem::remove(output);
    CHECK(!handle_is_valid(git::line_counts_between(context, repository, string(option), string(third)).handle) && strstr(error(), "not an object name") && !filesystem::exists(output));
    // The refusals at the door.
    CHECK(!handle_is_valid(git::line_counts(context, repository, (git::side_t)7).handle) && strstr(error(), "no enumerator"));
    CHECK(!handle_is_valid(git::line_counts(context, repository, git::side_t::unstaged, string_t{"a\0b", 3}).handle) && strstr(error(), "zero byte"));
    CHECK(!handle_is_valid(git::line_counts_between(context, repository, {}, string("HEAD")).handle) && strstr(error(), "not an object name"));
    git::close(context, repository);

    // Before the first commit: the staged side against the empty tree, every staged file's lines added.
    char unborn[PATH_MAX];
    _join(unborn, sizeof(unborn), g_scratch, "line-counts-unborn");
    const char *init[] = {"init", "-q", "-b", "main", "--template=", unborn};
    CHECK(_git(g_scratch, init, PYCO_COUNT_OF(init)) == 0);
    _join(path, sizeof(path), unborn, "first.txt");
    const char *add_first[] = {"add", "first.txt"};
    CHECK(filesystem::write_text(path, "x\ny\n") && _git(unborn, add_first, PYCO_COUNT_OF(add_first)) == 0);
    git::repository_t fresh = git::open(context, unborn);
    CHECK(_line_counted(context, git::line_counts(context, fresh, git::side_t::staged), &counts) && counts.file_count == 1 && _counted(counts, "first.txt") && _counted(counts, "first.txt")->added == 2);
    git::close(&counts);
    git::close(context, fresh);
}

// **A path's conflict marker size, as git resolves it** (`git::marker_sizes`): a size set for a pattern, none, a value
// that is no size, one past the cap, an attribute unset - on an untrusted handle and a trusted one alike, check-attr
// running no program; a path outside the work tree failing in git's words; the door's refusals; a cancelled ask.
static bool _marker_sized(git::context_t context, git::request_t asked, git::marker_sizes_t *sizes)
{
    *sizes = {};
    return handle_is_valid(asked.handle) && git::wait(context, asked, 60.0) && git::take(context, asked, sizes);
}

static void test_marker_sizes(git::context_t context)
{
    char root[PATH_MAX];
    char path[PATH_MAX];
    CHECK(_repository("marker-sizes", root, sizeof(root)));
    _join(path, sizeof(path), root, ".gitattributes");
    CHECK(filesystem::write_text(path, "*.md conflict-marker-size=9\n*.big conflict-marker-size=999\n*.bad conflict-marker-size=abc\n*.off -conflict-marker-size\n"));
    const string_t paths[] = {string("a.md"), string("b.txt"), string("c.big"), string("d.bad"), string("deep/e.off")};
    using kind_t = git::marker_size_kind_t;
    for (uint32_t trust = 0; trust < 2; trust++)
    {
        git::repository_t repository = git::open(context, root, nullptr, nullptr, {.trusted = trust == 1});
        git::marker_sizes_t sizes = {};
        CHECK(_marker_sized(context, git::marker_sizes(context, repository, paths, PYCO_COUNT_OF(paths)), &sizes) && sizes.size_count == 5);
        if (sizes.size_count == 5)
        {
            CHECK(_text_is(sizes.sizes[0].path, "a.md") && sizes.sizes[0].kind == kind_t::sized && sizes.sizes[0].size == 9);
            CHECK(_text_is(sizes.sizes[1].path, "b.txt") && sizes.sizes[1].kind == kind_t::unspecified && sizes.sizes[1].size == 7);
            CHECK(sizes.sizes[2].kind == kind_t::too_large && sizes.sizes[2].size == 0 && strcmp(sizes.sizes[2].value, "999") == 0);
            CHECK(sizes.sizes[3].kind == kind_t::not_a_size && sizes.sizes[3].size == 7 && strcmp(sizes.sizes[3].value, "abc") == 0);
            CHECK(_text_is(sizes.sizes[4].path, "deep/e.off") && sizes.sizes[4].kind == kind_t::not_a_size && sizes.sizes[4].size == 7 && strcmp(sizes.sizes[4].value, "unset") == 0);
        }
        git::close(&sizes);
        git::close(context, repository);
    }

    git::repository_t repository = git::open(context, root);
    git::marker_sizes_t sizes = {};
    // a path outside the work tree: git's refusal, in its words
    const string_t outside[] = {string("a.md"), string("../outside.md")};
    CHECK(!_marker_sized(context, git::marker_sizes(context, repository, outside, 2), &sizes) && strstr(error(), "outside") && !sizes.sizes);
    // the door's refusals, nothing started
    const string_t empty[] = {string("a.md"), string("")};
    const string_t zero[] = {string_t{"a\0b", 3}};
    CHECK(!handle_is_valid(git::marker_sizes(context, repository, paths, 0).handle) && strstr(error(), "no path"));
    CHECK(!handle_is_valid(git::marker_sizes(context, repository, empty, 2).handle) && strstr(error(), "an empty path"));
    CHECK(!handle_is_valid(git::marker_sizes(context, repository, zero, 1).handle) && strstr(error(), "zero byte"));
    CHECK(!handle_is_valid(git::marker_sizes(context, git::repository_t{}, paths, 1).handle) && strstr(error(), "no such repository"));
    // cancelled: no answer, and nothing left - the leak check says so
    git::request_t cancelled = git::marker_sizes(context, repository, paths, PYCO_COUNT_OF(paths));
    CHECK(handle_is_valid(cancelled.handle));
    git::cancel(context, cancelled);
    CHECK(!git::done(context, cancelled) && !git::take(context, cancelled, &sizes) && !sizes.sizes);
    git::request_t answered = git::marker_sizes(context, repository, paths, 1);
    CHECK(git::wait(context, answered, 60.0));
    git::cancel(context, answered); // answered and never taken
    git::close(context, repository);
}

static void test_changes(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("diffs", root, sizeof(root)));
    char path[PATH_MAX];
    _join(path, sizeof(path), root, "dir");
    filesystem::make_directory(path);
    CHECK(_write_lines(root, "edit.txt") && _write_lines(root, "gone.txt") && _write_lines(root, "exact.txt") && _write_lines(root, "close.txt") && _write_lines(root, "kind.txt"));
    CHECK(_write_lines(root, "dir/inside.txt") && _write_lines(root, ":colon.txt") && _commit_all(root, "before"));
    CHECK(_write_lines(root, "edit.txt", "edited\n") && _write_lines(root, "new.txt") && _write_lines(root, "dir/inside.txt", "edited\n") && _write_lines(root, ":colon.txt", "edited\n"));
    const char *moves[][4] = {{"rm", "-q", "gone.txt", nullptr}, {"mv", "exact.txt", "exact-moved.txt", nullptr}, {"mv", "close.txt", "close-moved.txt", nullptr}};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(moves); index++)
    {
        CHECK(_git(root, moves[index], moves[index][3] ? 4 : 3) == 0);
    }
    CHECK(_write_lines(root, "close-moved.txt", "one line more\n", "close.txt"));
    _join(path, sizeof(path), root, "kind.txt");
    CHECK(unlink(path) == 0 && symlink("edit.txt", path) == 0 && _commit_all(root, "after"));

    git::repository_t repository = git::open(context, root);
    git::changes_t changes = {};
    CHECK(_changes_of(context, repository, string("HEAD~"), string("HEAD"), &changes) && changes.entry_count == 8);
    const git::change_entry_t *change = _change_at(changes, "edit.txt");
    CHECK(change && change->change == git::change_t::modified && change->modes[0] == 0100644 && change->objects[0].length == 40 && change->objects[1].length == 40);
    change = _change_at(changes, "new.txt");
    CHECK(change && change->change == git::change_t::added && change->modes[0] == 0 && change->objects[0].length == 0 && change->modes[1] == 0100644);
    change = _change_at(changes, "gone.txt");
    CHECK(change && change->change == git::change_t::deleted && change->modes[1] == 0 && change->objects[1].length == 0);
    change = _change_at(changes, "exact-moved.txt");
    CHECK(change && change->change == git::change_t::renamed && change->score == 100 && _text_is(change->original_path, "exact.txt"));
    change = _change_at(changes, "close-moved.txt");
    CHECK(change && change->change == git::change_t::renamed && change->score >= 50 && change->score < 100 && _text_is(change->original_path, "close.txt"));
    change = _change_at(changes, "kind.txt");
    CHECK(change && change->change == git::change_t::type_changed && change->modes[0] == 0100644 && change->modes[1] == 0120000);
    CHECK(_change_at(changes, "dir/inside.txt") && _change_at(changes, ":colon.txt"));
    git::close(&changes);
    // kept to a directory, and to a path starting with ':' read literally
    CHECK(_changes_of(context, repository, string("HEAD~"), string("HEAD"), &changes, string("dir")) && changes.entry_count == 1 && _change_at(changes, "dir/inside.txt"));
    git::close(&changes);
    CHECK(_changes_of(context, repository, string("HEAD~"), string("HEAD"), &changes, string(":colon.txt")) && changes.entry_count == 1 && _change_at(changes, ":colon.txt"));
    git::close(&changes);

    // against the index: a staged change and a staged rename; the work tree's own change not among them
    CHECK(_write_lines(root, "edit.txt", "edited\nstaged\n"));
    const char *stage[] = {"add", "edit.txt"};
    const char *rename[] = {"mv", "new.txt", "renamed.txt"};
    CHECK(_git(root, stage, PYCO_COUNT_OF(stage)) == 0 && _git(root, rename, PYCO_COUNT_OF(rename)) == 0 && _write_lines(root, "dir/inside.txt", "not staged\n"));
    CHECK(_changes_of(context, repository, string("HEAD"), {}, &changes) && changes.entry_count == 2);
    change = _change_at(changes, "renamed.txt");
    CHECK(_change_at(changes, "edit.txt") && change && change->change == git::change_t::renamed && _text_is(change->original_path, "new.txt"));
    git::close(&changes);

    // a revision named "-x", never an option; none at all, refused
    CHECK(!_changes_of(context, repository, string("-x"), string("HEAD"), &changes) && strstr(error(), "-x"));
    CHECK(!handle_is_valid(git::changes(context, repository, {}, string("HEAD")).handle) && strstr(error(), "no revision"));

    // the rename limit pinned: the repository's own diff.renameLimit=1 first shown to cost plain git the close rename
    const char *limit[] = {"config", "diff.renameLimit", "1"};
    // every file a candidate, as the library's is - a pathspec of two would leave one a side, within any limit
    const char *plain[] = {"diff-tree", "-r", "-M", "--name-only", "--diff-filter=R", "HEAD~", "HEAD"};
    char said[256];
    CHECK(_git(root, plain, PYCO_COUNT_OF(plain), said, sizeof(said)) == 0 && strcmp(said, "close-moved.txt") == 0);
    CHECK(_git(root, limit, PYCO_COUNT_OF(limit)) == 0 && _git(root, plain, PYCO_COUNT_OF(plain), said, sizeof(said)) == 0 && strcmp(said, "exact-moved.txt") == 0); // the exact one alone
    CHECK(_changes_of(context, repository, string("HEAD~"), string("HEAD"), &changes) && _change_at(changes, "close-moved.txt") && _change_at(changes, "close-moved.txt")->change == git::change_t::renamed);
    git::close(&changes);
    const char *unlimit[] = {"config", "--unset", "diff.renameLimit"};
    CHECK(_git(root, unlimit, PYCO_COUNT_OF(unlimit)) == 0);

    // parsed on a worker of the jobs context the description names
    jobs::context_t workers = jobs::create({.worker_count = 2, .name = "git-tests", .allocator = g_allocator});
    git::context_t parsing = git::create({.allocator = g_allocator, .jobs = workers});
    git::repository_t there = git::open(parsing, root);
    CHECK(_changes_of(parsing, there, string("HEAD~"), string("HEAD"), &changes) && changes.entry_count == 8);
    git::close(&changes);
    git::destroy(parsing);
    jobs::destroy(workers);
    git::close(context, repository);
}

// **A submodule the project tells git to ignore is left out where git leaves it out**, as the person's own git does.
// A submodule moved: status lists it, unstaged, as plain git does; staged, changes and plain plumbing list it. With
// .gitmodules saying `ignore = all`, changes and plain plumbing leave the staged move out, and status still lists it -
// git's documented exception for a staged submodule - and once it is unstaged, status and plain git leave it out.
static void test_submodule_ignore(git::context_t context)
{
    char source[PATH_MAX];
    CHECK(_repository("ignored-source", source, sizeof(source)));
    char path[PATH_MAX];
    _join(path, sizeof(path), source, "file.txt");
    CHECK(filesystem::write_text(path, "ignored's own\n") && _commit_all(source, "its own"));
    char super[PATH_MAX];
    CHECK(_repository("ignored-super", super, sizeof(super)));
    const char *add[] = {"-c", "protocol.file.allow=always", "submodule", "add", "-q", source, "inner"};
    CHECK(_git(super, add, PYCO_COUNT_OF(add)) == 0 && _commit_all(super, "inner"));
    char inner[PATH_MAX];
    _join(inner, sizeof(inner), super, "inner");
    const char *back[] = {"checkout", "-q", "HEAD~"};
    CHECK(_git(inner, back, PYCO_COUNT_OF(back)) == 0);

    const char *cached[] = {"diff-index", "--cached", "--name-only", "HEAD", "--", "inner"};
    const char *plain_status[] = {"status", "--porcelain", "--", "inner"};
    const char *stage[] = {"add", "inner"};
    const char *unstage[] = {"reset", "-q", "--", "inner"};
    char said[256];
    git::repository_t repository = git::open(context, super);
    git::changes_t changes = {};
    git::status_t status = {};
    // moved, not staged: status lists it, as plain git does
    CHECK(_git(super, plain_status, PYCO_COUNT_OF(plain_status), said, sizeof(said)) == 0 && strstr(said, "inner"));
    CHECK(_status_of(context, super, &status) && _entry(status, "inner"));
    git::close(&status);
    // staged: changes and plain plumbing list it
    CHECK(_git(super, stage, PYCO_COUNT_OF(stage)) == 0);
    CHECK(_git(super, cached, PYCO_COUNT_OF(cached), said, sizeof(said)) == 0 && strcmp(said, "inner") == 0);
    CHECK(_changes_of(context, repository, string("HEAD"), {}, &changes) && _change_at(changes, "inner") && _change_at(changes, "inner")->modes[1] == 0160000);
    git::close(&changes);

    // ignore = all: the staged move left out of changes, as plain plumbing leaves it; status lists a staged one still
    const char *ignore[] = {"config", "-f", ".gitmodules", "submodule.inner.ignore", "all"};
    const char *modules[] = {"add", ".gitmodules"};
    CHECK(_git(super, ignore, PYCO_COUNT_OF(ignore)) == 0 && _git(super, modules, PYCO_COUNT_OF(modules)) == 0);
    CHECK(_git(super, cached, PYCO_COUNT_OF(cached), said, sizeof(said)) == 0 && said[0] == 0);
    CHECK(_changes_of(context, repository, string("HEAD"), {}, &changes) && !_change_at(changes, "inner") && _change_at(changes, ".gitmodules"));
    git::close(&changes);
    CHECK(_git(super, plain_status, PYCO_COUNT_OF(plain_status), said, sizeof(said)) == 0 && strstr(said, "inner"));
    CHECK(_status_of(context, super, &status) && _entry(status, "inner"));
    git::close(&status);
    // unstaged again: status leaves it out, as plain git does
    CHECK(_git(super, unstage, PYCO_COUNT_OF(unstage)) == 0);
    CHECK(_git(super, plain_status, PYCO_COUNT_OF(plain_status), said, sizeof(said)) == 0 && said[0] == 0);
    CHECK(_status_of(context, super, &status) && !_entry(status, "inner"));
    git::close(&status);
    git::close(context, repository);
}

// The gutter's base for `path` at HEAD, as checkout writes it (or as stored), decoded as load_code decodes a file,
// diffed against `buffer` and made change ranges: -> how many, the first into `first`.
static uint32_t _gutter(git::context_t context, git::repository_t repository, const char *path, const char *buffer, bool as_checkout, bool decode, ui::code_change_range_t *first)
{
    git::entry_t entry = {};
    git::blob_t blob = {};
    uint32_t count = UINT32_MAX;
    if (_entry_of(context, repository, string("HEAD"), string(path), &entry))
    {
        char name[96];
        snprintf(name, sizeof(name), "%.*s", (int)entry.objects[0].length, entry.objects[0].data);
        if (_blob_of(context, repository, name, &blob, as_checkout ? path : nullptr))
        {
            text::decoded_text_t decoded = {};
            bool read = !decode || text::decode_text(blob.bytes.data, blob.bytes.length, g_allocator, &decoded);
            string_t base = decode ? decoded.text : blob.bytes;
            text::diff_t diff = {};
            text::diff(base, string(buffer), g_allocator, &diff);
            list_t<ui::code_change_range_t> ranges = {};
            ui::make_code_changes(diff, g_allocator, &ranges);
            count = read ? ranges.length : UINT32_MAX;
            if (ranges.length)
            {
                *first = ranges.data[0];
            }
            list_free(&ranges);
            text::diff_free(&diff);
            text::decoded_text_free(&decoded);
        }
        git::close(&blob);
    }
    git::close(&entry);
    return count;
}

// **The gutter, end to end**: a file with an `eol=crlf` attribute and one with a UTF-16
// working-tree-encoding, each edited on one line in a buffer that holds what load_code would - CRLF, and UTF-8. The
// base as checkout writes it, decoded, marks that one line; as stored, or not decoded, every line - shown first, so
// that the case asks of a difference that is there.
static void test_gutter(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("gutter", root, sizeof(root)));
    char path[PATH_MAX];
    _join(path, sizeof(path), root, ".gitattributes");
    CHECK(filesystem::write_text(path, "crlf.txt text eol=crlf\n*.u16 working-tree-encoding=UTF-16\n"));
    _join(path, sizeof(path), root, "crlf.txt");
    CHECK(filesystem::write_text(path, "x\r\ny\r\nz\r\n"));
    // "one\ntwo\nthree\n" as UTF-16 with its mark, as an editor in UTF-16 saves it
    const char *words = "one\ntwo\nthree\n";
    uint8_t wide[2 + 2 * 14] = {0xfe, 0xff};
    for (uint32_t index = 0; index < 14; index++)
    {
        wide[2 + 2 * index] = 0;
        wide[3 + 2 * index] = (uint8_t)words[index];
    }
    _join(path, sizeof(path), root, "a.u16");
    CHECK(filesystem::write(path, wide, sizeof(wide)) && _commit_all(root, "converted"));

    git::repository_t repository = git::open(context, root);
    ui::code_change_range_t first = {};
    CHECK(_gutter(context, repository, "crlf.txt", "x\r\nY\r\nz\r\n", true, true, &first) == 1 && first.kind == ui::code_change_t::modified && first.begin == 3 && first.end == 6);
    CHECK(_gutter(context, repository, "crlf.txt", "x\r\nY\r\nz\r\n", false, true, &first) == 1 && first.begin == 0 && first.end == 9); // as stored: every line
    CHECK(_gutter(context, repository, "a.u16", "one\nTWO\nthree\n", true, true, &first) == 1 && first.kind == ui::code_change_t::modified && first.begin == 4 && first.end == 8);
    CHECK(_gutter(context, repository, "a.u16", "one\nTWO\nthree\n", true, false, &first) == 1 && first.begin == 0 && first.end == 14); // not decoded: every line
    git::close(context, repository);
}

// ---- blame, through git ----

// A blame asked, waited for and taken: -> true when it was answered.
static bool _blame_of(git::context_t context, git::repository_t repository, const char *path, git::blame_t *blame, string_t revision = {}, string_t contents = {}, uint32_t flags = 0)
{
    git::request_t asked = git::blame(context, repository, string(path), revision, contents, flags);
    return git::wait(context, asked, 60.0) && git::take(context, asked, blame);
}

// The commit a blame gives line `line`, or null.
static const git::blame_commit_t *_blamed(const git::blame_t &blame, uint32_t line)
{
    for (uint32_t index = 0; index < blame.range_count; index++)
    {
        const git::blame_range_t &range = blame.ranges[index];
        if (line >= range.line && line < range.line + range.count)
        {
            return &blame.commits[range.commit];
        }
    }
    return nullptr;
}

// ... and its range.
static const git::blame_range_t *_blamed_range(const git::blame_t &blame, uint32_t line)
{
    for (uint32_t index = 0; index < blame.range_count; index++)
    {
        if (line >= blame.ranges[index].line && line < blame.ranges[index].line + blame.ranges[index].count)
        {
            return &blame.ranges[index];
        }
    }
    return nullptr;
}

// Line `line` blamed on the contents' own lines (`expected`), or on a commit.
static bool _uncommitted(const git::blame_t &blame, uint32_t line, bool expected = true)
{
    const git::blame_commit_t *commit = _blamed(blame, line);
    return commit && commit->uncommitted == expected;
}

// Line `line` blamed on a commit by `author`.
static bool _blamed_on(const git::blame_t &blame, uint32_t line, const char *author)
{
    const git::blame_commit_t *commit = _blamed(blame, line);
    return commit && _text_is(commit->author, author);
}

// Every line from 0 to `lines` covered once by the ranges.
static bool _covers(const git::blame_t &blame, uint32_t lines)
{
    uint32_t total = 0;
    for (uint32_t index = 0; index < blame.range_count; index++)
    {
        total += blame.ranges[index].count;
    }
    bool each = total == lines;
    for (uint32_t line = 0; each && line < lines; line++)
    {
        each = _blamed(blame, line) != nullptr;
    }
    return each;
}

// git committed as `author` on `date`.
static bool _commit_as(const char *root, const char *author, const char *date, const char *message)
{
    char who[128];
    char when[64];
    snprintf(who, sizeof(who), "--author=%s", author);
    snprintf(when, sizeof(when), "--date=%s", date);
    const char *add[] = {"add", "-A"};
    const char *commit[] = {"commit", "-q", who, when, "-m", message};
    return _git(root, add, PYCO_COUNT_OF(add)) == 0 && _git(root, commit, PYCO_COUNT_OF(commit)) == 0;
}

// git with `input` on its standard input: -> its exit code, and what it said on its error stream into `said` - all of
// it, as far as it fits: git's hints come before its errors.
static int32_t _git_reading(const char *directory, const char *const *arguments, uint32_t count, string_t input, char *said, size_t capacity)
{
    const char *argv[24] = {"git"};
    for (uint32_t index = 0; index < count && index + 1 < PYCO_COUNT_OF(argv); index++)
    {
        argv[index + 1] = arguments[index];
    }
    process::spawn_description_t description = {};
    description.arguments = argv;
    description.argument_count = count + 1;
    description.directory = directory;
    description.input = process::stream_mode_t::pipe;
    description.output = process::stream_mode_t::pipe;
    description.error = process::stream_mode_t::pipe;
    description.timeout = 30.0;
    process::process_t child = process::spawn(g_processes, description);
    if (!handle_is_valid(child.handle))
    {
        return -1;
    }
    process::write(g_processes, child, input);
    process::close_input(g_processes, child);
    size_t taken = 0;
    char chunk[4096];
    while (!process::at_end(g_processes, child, process::stream_t::output) || !process::at_end(g_processes, child, process::stream_t::error))
    {
        process::wait_output(g_processes, child, 1.0);
        while (process::read(g_processes, child, process::stream_t::output, chunk, sizeof(chunk)))
        {
        }
        for (uint32_t got = process::read(g_processes, child, process::stream_t::error, chunk, sizeof(chunk)); got; got = process::read(g_processes, child, process::stream_t::error, chunk, sizeof(chunk)))
        {
            size_t kept = taken + 1 < capacity ? minimum((size_t)got, capacity - 1 - taken) : 0;
            memcpy(said + taken, chunk, kept);
            taken += kept;
        }
    }
    said[taken] = 0;
    process::exit_t ending = {};
    bool ended = process::wait(g_processes, child, 30.0, &ending);
    process::release(g_processes, child);
    return ended && !ending.signal ? ending.code : -1;
}

// **Which commit each line came from**: HEAD's version, a file renamed since its lines were written, a name git
// quotes; the buffer's version with a line added at the top and lines gone; the index's version; .mailmap honoured and
// the project's ignored revisions not read; lines moved, with and without BLAME_MOVES; a revision by its name, and anything
// else refused before git starts; a path HEAD lacks in git's words; a 5 MB buffer; CRLF and UTF-16 contents in the
// work tree's form; parts taken while it runs; a cancel mid-run; and take_part on a request of another kind.
static void test_blame(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("blamed", root, sizeof(root)));
    char path[PATH_MAX];
    const char odd[] = "n\xc3\xa9w\nline.txt";
    _join(path, sizeof(path), root, "f.txt");
    CHECK(filesystem::write_text(path, "one\ntwo\nthree\n"));
    _join(path, sizeof(path), root, odd);
    CHECK(filesystem::write_text(path, "odd\n") && _commit_as(root, "Ann <ann@example.com>", "2001-01-02T00:00:00Z", "first"));
    _join(path, sizeof(path), root, "f.txt");
    CHECK(filesystem::write_text(path, "one\nTWO\nthree\nfour\n") && _commit_as(root, "Bob <bob@example.com>", "2002-01-01T00:00:00Z", "second"));
    char bob[96];
    CHECK(_object_of(root, "HEAD", bob, sizeof(bob)));
    const char *move[] = {"mv", "f.txt", "g.txt"};
    CHECK(_git(root, move, PYCO_COUNT_OF(move)) == 0 && _commit_as(root, "Cid <cid@example.com>", "2003-01-01T00:00:00Z", "moved"));

    git::repository_t repository = git::open(context, root);
    git::blame_t blame = {};
    // HEAD's: Ann's lines and Bob's, each under the name the file had then
    CHECK(_blame_of(context, repository, "g.txt", &blame) && _covers(blame, 4));
    const git::blame_commit_t *commit = _blamed(blame, 1);
    CHECK(commit && _text_is(commit->author, "Bob") && _text_is(commit->author_mail, "<bob@example.com>") && _text_is(commit->summary, "second") && _text_is(commit->object_name, bob) && commit->author_time == 1009843200);
    CHECK(_blamed(blame, 3) == commit && _blamed_on(blame, 0, "Ann") && _blamed(blame, 2) == _blamed(blame, 0));
    CHECK(_blamed_range(blame, 1) && _text_is(_blamed_range(blame, 1)->path, "f.txt") && _blamed_range(blame, 1)->source_line == 1); // its name then
    git::close(&blame);
    CHECK(_blame_of(context, repository, odd, &blame) && _covers(blame, 1) && _blamed_range(blame, 0) && _blamed_range(blame, 0)->path.length == sizeof(odd) - 1 && memcmp(_blamed_range(blame, 0)->path.data, odd, sizeof(odd) - 1) == 0);
    git::close(&blame);

    // the buffer's: a line added at the top, the last two gone
    CHECK(_blame_of(context, repository, "g.txt", &blame, {}, string("zero\none\nTWO\n")) && _covers(blame, 3));
    CHECK(_uncommitted(blame, 0) && _blamed(blame, 0)->author.length == 0);
    CHECK(_blamed_on(blame, 1, "Ann") && _blamed_range(blame, 1)->source_line == 0 && _blamed_on(blame, 2, "Bob"));
    git::close(&blame);
    CHECK(_blame_of(context, repository, "g.txt", &blame, {}, string("")) && blame.range_count == 0); // an empty buffer: nothing to blame
    git::close(&blame);

    // the index's: a line staged, its version as checkout writes it
    _join(path, sizeof(path), root, "g.txt");
    const char *stage[] = {"add", "g.txt"};
    CHECK(filesystem::write_text(path, "one\nSTAGED\nthree\nfour\n") && _git(root, stage, PYCO_COUNT_OF(stage)) == 0 && filesystem::write_text(path, "one\nTWO\nthree\nfour\n"));
    git::entry_t entry = {};
    CHECK(_entry_of(context, repository, {}, string("g.txt"), &entry));
    char staged[96];
    snprintf(staged, sizeof(staged), "%.*s", (int)entry.objects[0].length, entry.objects[0].data);
    git::close(&entry);
    git::blob_t base = {};
    CHECK(_blob_of(context, repository, staged, &base, "g.txt"));
    CHECK(_blame_of(context, repository, "g.txt", &blame, {}, base.bytes) && _covers(blame, 4) && _uncommitted(blame, 1) && _uncommitted(blame, 0, false));
    git::close(&blame);
    git::close(&base);
    const char *unstage[] = {"reset", "-q", "--", "g.txt"};
    CHECK(_git(root, unstage, PYCO_COUNT_OF(unstage)) == 0);

    // HEAD's, with the work tree's file changed on disk: never the disk's - blame with neither would read it
    CHECK(filesystem::write_text(path, "one\nON DISK\nthree\nfour\n"));
    CHECK(_blame_of(context, repository, "g.txt", &blame) && _covers(blame, 4) && _blamed_on(blame, 1, "Bob"));
    git::close(&blame);
    CHECK(filesystem::write_text(path, "one\nTWO\nthree\nfour\n"));

    // .mailmap: the person's names, as their blame shows them
    _join(path, sizeof(path), root, ".mailmap");
    CHECK(filesystem::write_text(path, "Mapped Bob <bob@new.example.com> Bob <bob@example.com>\n"));
    CHECK(_blame_of(context, repository, "g.txt", &blame) && _blamed_on(blame, 1, "Mapped Bob") && _text_is(_blamed(blame, 1)->author_mail, "<bob@new.example.com>"));
    git::close(&blame);
    filesystem::remove(path);
    // the project's ignored revisions are not read (`--no-ignore-revs-file`: the file it names could be
    // a device or a FIFO): Bob's changed line stays Bob's - the cost, said in docs/git.md
    _join(path, sizeof(path), root, "ignored-revisions");
    char ignored[128];
    snprintf(ignored, sizeof(ignored), "%s\n", bob);
    const char *ignore[] = {"config", "blame.ignoreRevsFile", "ignored-revisions"};
    const char *unignore[] = {"config", "--unset", "blame.ignoreRevsFile"};
    CHECK(filesystem::write_text(path, ignored) && _git(root, ignore, PYCO_COUNT_OF(ignore)) == 0);
    CHECK(_blame_of(context, repository, "g.txt", &blame) && _blamed(blame, 1) && _text_is(_blamed(blame, 1)->object_name, bob));
    git::close(&blame);
    CHECK(_git(root, unignore, PYCO_COUNT_OF(unignore)) == 0);
    filesystem::remove(path);

    // a revision by its name - Bob's, before the move - and anything else refused before git starts
    CHECK(_blame_of(context, repository, "f.txt", &blame, string(bob)) && _covers(blame, 4) && _blamed_on(blame, 3, "Bob"));
    git::close(&blame);
    const char *refused[] = {"-x", "HEAD", "0123abc"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(refused); index++)
    {
        CHECK(!handle_is_valid(git::blame(context, repository, string("g.txt"), string(refused[index])).handle) && strstr(error(), "is not an object name"));
    }
    CHECK(!handle_is_valid(git::blame(context, repository, {}).handle) && strstr(error(), "no path"));
    CHECK(!_blame_of(context, repository, "nothere.txt", &blame) && error()[0] && blame.range_count == 0); // git's words

    // A range of lines - the current line's: line 1 (Bob's) alone, at the file's own number; two lines from 2; a range
    // past the file's end in git's words, not a hang; 0 the whole file as before; a first line with no count refused.
    git::request_t ranged = git::blame(context, repository, string("g.txt"), {}, {}, 0, 1, 1);
    CHECK(git::wait(context, ranged, 60.0) && git::take(context, ranged, &blame) && blame.range_count == 1 && blame.ranges[0].line == 1 && blame.ranges[0].count == 1);
    CHECK(_blamed_on(blame, 1, "Bob") && !_blamed(blame, 0) && !_blamed(blame, 2));
    git::close(&blame);
    ranged = git::blame(context, repository, string("g.txt"), {}, {}, 0, 2, 2);
    CHECK(git::wait(context, ranged, 60.0) && git::take(context, ranged, &blame) && _blamed_on(blame, 2, "Ann") && _blamed_on(blame, 3, "Bob") && !_blamed(blame, 1));
    git::close(&blame);
    ranged = git::blame(context, repository, string("g.txt"), {}, {}, 0, 40, 1);
    CHECK(handle_is_valid(ranged.handle) && git::wait(context, ranged, 60.0) && !git::take(context, ranged, &blame) && strstr(error(), "lines") && blame.range_count == 0);
    CHECK(_blame_of(context, repository, "g.txt", &blame) && _covers(blame, 4));
    git::close(&blame);
    CHECK(!handle_is_valid(git::blame(context, repository, string("g.txt"), {}, {}, 0, 3, 0).handle) && strstr(error(), "no count"));
    CHECK(!handle_is_valid(git::blame(context, repository, string("g.txt"), {}, {}, 0, UINT32_MAX, 2).handle) && strstr(error(), "UINT32_MAX"));

    // lines moved down the file: the moved block blamed on the move, and with BLAME_MOVES on where it was written
    char block[1024];
    size_t at = 0;
    for (uint32_t line = 0; line < 8; line++)
    {
        at += (size_t)snprintf(block + at, sizeof(block) - at, "first block line %u with words enough to move\n", line);
    }
    size_t first_block = at; // where the second begins: the swap's seam
    for (uint32_t line = 0; line < 8; line++)
    {
        at += (size_t)snprintf(block + at, sizeof(block) - at, "second block line %u with words enough to move\n", line);
    }
    _join(path, sizeof(path), root, "moves.txt");
    CHECK(filesystem::write_text(path, block) && _commit_as(root, "Ann <ann@example.com>", "2004-01-01T00:00:00Z", "blocks"));
    char swapped[1024];
    memcpy(swapped, block + first_block, at - first_block);
    memcpy(swapped + (at - first_block), block, first_block);
    swapped[at] = 0;
    CHECK(filesystem::write_text(path, swapped) && _commit_as(root, "Dee <dee@example.com>", "2005-01-01T00:00:00Z", "swapped"));
    uint32_t by_dee = 0;
    CHECK(_blame_of(context, repository, "moves.txt", &blame) && _covers(blame, 16));
    for (uint32_t line = 0; line < 16; line++)
    {
        by_dee += _blamed_on(blame, line, "Dee");
    }
    CHECK(by_dee > 0); // without it, half the move is the mover's
    git::close(&blame);
    by_dee = 0;
    CHECK(_blame_of(context, repository, "moves.txt", &blame, {}, {}, git::BLAME_MOVES) && _covers(blame, 16));
    for (uint32_t line = 0; line < 16; line++)
    {
        by_dee += _blamed_on(blame, line, "Dee");
    }
    CHECK(by_dee == 0);
    git::close(&blame);

    // a 5 MB buffer: the whole of it written to git's input, every line blamed
    uint32_t lines = 110000;
    char *large = allocate_array<char>(g_allocator, (size_t)lines * 49 + 1);
    size_t large_length = 0;
    for (uint32_t line = 0; line < lines; line++)
    {
        large_length += (size_t)snprintf(large + large_length, 49 + 1, "line %043u\n", line); // 49 bytes a line
    }
    CHECK(large_length > 5000000);
    CHECK(_blame_of(context, repository, "g.txt", &blame, {}, {large, (uint32_t)large_length}) && _covers(blame, lines));
    git::close(&blame);

    // parts while it runs: all of them together every line once, each part's ranges citing its own commits
    git::request_t asked = git::blame(context, repository, string("g.txt"), {}, {large, (uint32_t)large_length});
    uint32_t covered = 0;
    bool whole = true;
    float64_t until = now() + 60.0;
    bool parted = handle_is_valid(asked.handle);
    CHECK(parted);
    while (parted && !git::done(context, asked) && now() < until)
    {
        git::blame_t part = {};
        parted = git::take_part(context, asked, &part);
        for (uint32_t index = 0; index < part.range_count; index++)
        {
            covered += part.ranges[index].count;
            whole = whole && part.ranges[index].commit < part.commit_count;
        }
        git::close(&part);
        thread_sleep(1);
    }
    CHECK(parted); // every part given, to the end
    CHECK(git::take(context, asked, &blame));
    for (uint32_t index = 0; index < blame.range_count; index++)
    {
        covered += blame.ranges[index].count;
        whole = whole && blame.ranges[index].commit < blame.commit_count;
    }
    git::close(&blame);
    CHECK(covered == lines && whole);

    // cancelled while it runs: its git killed and reaped
    asked = git::blame(context, repository, string("g.txt"), {}, {large, (uint32_t)large_length}, git::BLAME_MOVES | git::BLAME_COPIES);
    git::git_context_t *state = git::_context(context);
    lock(state->mutex);
    git::_request_slot_t *slot = pool_get(&state->requests, asked.handle);
    process::process_t child = slot ? slot->child : process::process_t{};
    unlock(state->mutex);
    int32_t pid = process::pid(state->processes, child);
    git::cancel(context, asked);
    until = now() + 10.0;
    while (pid > 0 && kill(pid, 0) == 0 && now() < until)
    {
        thread_sleep(5);
    }
    CHECK(pid > 0 && kill(pid, 0) != 0);
    free(g_allocator, large, (size_t)lines * 49 + 1);

    // take_part of a request that is no blame
    git::request_t status = git::status(context, repository);
    CHECK(!git::take_part(context, status, &blame) && strstr(error(), "no blame"));
    git::cancel(context, status);
    git::close(context, repository);

    // CRLF and UTF-16 contents, in the work tree's form: one line not committed. A UTF-8 buffer for the UTF-16 path
    // first shown to draw git's error - it wants the file's own encoding
    char gutter[PATH_MAX];
    _join(gutter, sizeof(gutter), g_scratch, "gutter");
    char real[PATH_MAX];
    CHECK(realpath(gutter, real) != nullptr);
    repository = git::open(context, real);
    CHECK(_blame_of(context, repository, "crlf.txt", &blame, {}, string("x\r\nY\r\nz\r\n")) && _covers(blame, 3) && _uncommitted(blame, 1) && _uncommitted(blame, 0, false) && _uncommitted(blame, 2, false));
    git::close(&blame);
    const char *utf8[] = {"blame", "--incremental", "--contents", "-", "HEAD", "--", "a.u16"};
    char said[1024];
    CHECK(_git_reading(real, utf8, PYCO_COUNT_OF(utf8), string("one\nTWO\nthree\n"), said, sizeof(said)) == 0 && strstr(said, "BOM is required"));
    const char *words = "one\nTWO\nthree\n";
    uint8_t wide[2 + 2 * 14] = {0xfe, 0xff};
    for (uint32_t index = 0; index < 14; index++)
    {
        wide[3 + 2 * index] = (uint8_t)words[index];
    }
    CHECK(_blame_of(context, repository, "a.u16", &blame, {}, {(const char *)wide, sizeof(wide)}) && _covers(blame, 3) && _uncommitted(blame, 1) && _uncommitted(blame, 0, false) && _uncommitted(blame, 2, false));
    git::close(&blame);
    git::close(context, repository);
}

// **Parts taken on a second thread**: a worker takes parts of one blame while the main thread waits on another of the
// same repository. For the sanitizer's gate.
struct _part_taker_t
{
    git::context_t context;
    git::request_t request;
    uint32_t covered;
};

static void _take_parts_job(void *user_data, uint32_t worker_index)
{
    PYCO_UNUSED(worker_index);
    _part_taker_t *taker = (_part_taker_t *)user_data;
    float64_t until = now() + 60.0;
    while (!git::done(taker->context, taker->request) && now() < until)
    {
        git::blame_t part = {};
        if (git::take_part(taker->context, taker->request, &part))
        {
            for (uint32_t index = 0; index < part.range_count; index++)
            {
                taker->covered += part.ranges[index].count;
            }
        }
        git::close(&part);
        thread_sleep(1);
    }
}

static void test_blame_threads(git::context_t context)
{
    char root[PATH_MAX];
    _join(root, sizeof(root), g_scratch, "blamed");
    char real[PATH_MAX];
    CHECK(realpath(root, real) != nullptr);
    git::repository_t repository = git::open(context, real);
    jobs::context_t workers = jobs::create({.worker_count = 1, .name = "git-part-takers", .allocator = g_allocator});
    for (uint32_t round = 0; round < 3; round++)
    {
        _part_taker_t taker = {context, git::blame(context, repository, string("g.txt")), 0};
        git::request_t mine = git::blame(context, repository, string("moves.txt"));
        jobs::wait_group_t group = {};
        CHECK(jobs::run(workers, {_take_parts_job, &taker}, &group));
        git::blame_t blame = {};
        CHECK(git::wait(context, mine, 30.0) && git::take(context, mine, &blame) && _covers(blame, 16));
        git::close(&blame);
        jobs::wait(workers, &group);
        CHECK(git::take(context, taker.request, &blame));
        for (uint32_t index = 0; index < blame.range_count; index++)
        {
            taker.covered += blame.ranges[index].count;
        }
        git::close(&blame);
        CHECK(taker.covered == 4);
    }
    jobs::destroy(workers);
    git::close(context, repository);
}

// ---- log, refs and worktrees, through git ----

// A program run in `directory` to its end, its output read and dropped: -> its exit code, -1 when it could not run.
static int32_t _program(const char *directory, const char *const *argv, uint32_t count)
{
    process::spawn_description_t description = {};
    description.arguments = argv;
    description.argument_count = count;
    description.directory = directory;
    description.timeout = 60.0;
    process::process_t child = process::spawn(g_processes, description);
    if (!handle_is_valid(child.handle))
    {
        return -1;
    }
    process::exit_t ending = {};
    bool ended = process::wait(g_processes, child, 60.0, &ending);
    process::release(g_processes, child);
    return ended && !ending.signal ? ending.code : -1;
}

// A whole log asked, its parts taken as it runs, and the rest at its end, into `commits` (names) and `subjects`:
// -> how many, or UINT32_MAX when it failed.
static uint32_t _log_taken(git::context_t context, git::request_t asked, char (*subjects)[64], uint32_t capacity, char (*names)[96]);

static uint32_t _log_of(git::context_t context, git::repository_t repository, char (*subjects)[64], uint32_t capacity, string_t revision = {}, string_t path = {}, uint32_t skip = 0, uint32_t count = 0, uint32_t flags = 0, char (*names)[96] = nullptr)
{
    return _log_taken(context, git::log(context, repository, revision, path, skip, count, flags), subjects, capacity, names);
}

// ... any log request: its parts taken as it runs, the rest at its end.
static uint32_t _log_taken(git::context_t context, git::request_t asked, char (*subjects)[64], uint32_t capacity, char (*names)[96])
{
    if (!handle_is_valid(asked.handle))
    {
        return UINT32_MAX;
    }
    uint32_t total = 0;
    bool whole = true;
    float64_t until = now() + 60.0;
    for (bool finished = false; whole && !finished && now() < until;)
    {
        finished = git::done(context, asked);
        git::log_t part = {};
        whole = finished ? git::take(context, asked, &part) : git::take_part(context, asked, &part);
        CHECK(finished || part.commit_count <= git::LOG_PART_COMMITS); // a part at most LOG_PART_COMMITS; the rest whole
        for (uint32_t index = 0; index < part.commit_count; index++, total++)
        {
            if (total < capacity)
            {
                snprintf(subjects[total], sizeof(subjects[total]), "%.*s", (int)part.commits[index].subject.length, part.commits[index].subject.data);
                if (names)
                {
                    snprintf(names[total], sizeof(names[total]), "%.*s", (int)part.commits[index].object_name.length, part.commits[index].object_name.data);
                }
            }
        }
        git::close(&part);
        thread_sleep(finished ? 0 : 1);
    }
    if (!whole)
    {
        git::cancel(context, asked);
    }
    return whole ? total : UINT32_MAX;
}

// **The commits that led here**: authors through .mailmap, a merge's parents; pages from one tip, a commit made
// between them not shifting the second; a file's history across its rename with LOG_FOLLOW, and without it under
// log.follow=true - first shown to follow on plain git - not; a signed commit under log.showSignature and an
// ISO-8859-1 log.outputEncoding, each first shown to change plain git's output; every ref's commits; a revision that
// is no object name refused.
static void test_log(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("history", root, sizeof(root)));
    char path[PATH_MAX];
    _join(path, sizeof(path), root, "a.txt");
    CHECK(filesystem::write_text(path, "a\n") && _commit_as(root, "Ann <ann@example.com>", "2001-01-03T00:00:00Z", "alpha"));
    const char *branch[] = {"branch", "side"};
    CHECK(_git(root, branch, PYCO_COUNT_OF(branch)) == 0);
    CHECK(filesystem::write_text(path, "a\nb\n") && _commit_as(root, "Bob <bob@example.com>", "2002-01-01T00:00:00Z", "beta\n\nthe body\nof two lines"));
    const char *side[] = {"checkout", "-q", "side"};
    const char *back[] = {"checkout", "-q", "main"};
    const char *merge[] = {"merge", "-q", "--no-ff", "-m", "merged side", "side"};
    _join(path, sizeof(path), root, "s.txt");
    CHECK(_git(root, side, PYCO_COUNT_OF(side)) == 0 && filesystem::write_text(path, "s\n") && _commit_as(root, "Ann <ann@example.com>", "2002-06-01T00:00:00Z", "on side"));
    CHECK(_git(root, back, PYCO_COUNT_OF(back)) == 0 && _git(root, merge, PYCO_COUNT_OF(merge)) == 0);
    _join(path, sizeof(path), root, ".mailmap");
    CHECK(filesystem::write_text(path, "Mapped Bob <bob@new.example.com> Bob <bob@example.com>\n"));

    git::repository_t repository = git::open(context, root);
    git::request_t asked = git::log(context, repository);
    git::log_t log = {};
    CHECK(git::wait(context, asked, 30.0) && git::take(context, asked, &log) && log.commit_count == 5);
    const git::log_commit_t *merged = log.commit_count ? &log.commits[0] : nullptr;
    CHECK(merged && _text_is(merged->subject, "merged side") && merged->parent_count == 2);
    const git::log_commit_t *beta = nullptr;
    for (uint32_t index = 0; index < log.commit_count; index++)
    {
        beta = _text_is(log.commits[index].subject, "beta") ? &log.commits[index] : beta;
    }
    CHECK(beta && _text_is(beta->body, "the body\nof two lines\n") && _text_is(beta->author, "Mapped Bob") && _text_is(beta->author_mail, "bob@new.example.com") && beta->author_time == 1009843200 && beta->parent_count == 1);
    git::close(&log);

    // pages from one tip: a commit made between them does not shift the second
    char subjects[8][64];
    char names[8][96];
    CHECK(_log_of(context, repository, subjects, 8, {}, {}, 0, 2, 0, names) == 2);
    char tip[96];
    snprintf(tip, sizeof(tip), "%s", names[0]);
    char second_page[2][64];
    CHECK(_log_of(context, repository, second_page, 2, string(tip), {}, 2, 2) == 2);
    _join(path, sizeof(path), root, "a.txt");
    CHECK(filesystem::write_text(path, "a\nb\nc\n") && _commit_as(root, "Ann <ann@example.com>", "2003-01-01T00:00:00Z", "gamma"));
    char again[2][64];
    CHECK(_log_of(context, repository, again, 2, string(tip), {}, 2, 2) == 2 && strcmp(again[0], second_page[0]) == 0 && strcmp(again[1], second_page[1]) == 0);
    CHECK(_log_of(context, repository, subjects, 8, {}, {}, 0, 1) == 1 && strcmp(subjects[0], "gamma") == 0); // HEAD has moved on

    // a file's history across its rename: with LOG_FOLLOW; without, never - log.follow=true shown first on plain git
    const char *rename[] = {"mv", "a.txt", "renamed.txt"};
    CHECK(_git(root, rename, PYCO_COUNT_OF(rename)) == 0 && _commit_as(root, "Ann <ann@example.com>", "2004-01-01T00:00:00Z", "renamed"));
    CHECK(_log_of(context, repository, subjects, 8, {}, string("renamed.txt"), 0, 0, git::LOG_FOLLOW) == 4 && strcmp(subjects[3], "alpha") == 0);
    const char *follow[] = {"config", "log.follow", "true"};
    const char *plain[] = {"log", "--format=%s", "--", "renamed.txt"};
    char said[256];
    CHECK(_git(root, follow, PYCO_COUNT_OF(follow)) == 0 && _git_lines(root, plain, PYCO_COUNT_OF(plain), said, sizeof(said)) == 0 && strcmp(said, "renamed|gamma|beta|alpha|") == 0);
    CHECK(!handle_is_valid(git::log(context, repository, {}, string("renamed.txt"), 1, 0, git::LOG_FOLLOW).handle) && strstr(error(), "whole")); // --follow with --skip answers nothing
    CHECK(_log_of(context, repository, subjects, 8, {}, string("renamed.txt")) == 1 && strcmp(subjects[0], "renamed") == 0);
    const char *unfollow[] = {"config", "--unset", "log.follow"};
    CHECK(_git(root, unfollow, PYCO_COUNT_OF(unfollow)) == 0);

    // a signed commit under log.showSignature: plain git puts what it checked among its output, the library never
    char key[PATH_MAX];
    _join(key, sizeof(key), g_scratch, "signing-key");
    const char *keygen[] = {"ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", key};
    char public_key[PATH_MAX + 8];
    snprintf(public_key, sizeof(public_key), "user.signingkey=%s.pub", key);
    const char *signed_commit[] = {"-c", "gpg.format=ssh", "-c", public_key, "commit", "-q", "-S", "--allow-empty", "-m", "signed"};
    const char *show[] = {"config", "log.showSignature", "true"};
    const char *last[] = {"log", "-1", "--format=%s"};
    CHECK(_program(g_scratch, keygen, PYCO_COUNT_OF(keygen)) == 0 && _git(root, signed_commit, PYCO_COUNT_OF(signed_commit)) == 0 && _git(root, show, PYCO_COUNT_OF(show)) == 0);
    CHECK(_git(root, last, PYCO_COUNT_OF(last), said, sizeof(said)) == 0 && strcmp(said, "signed") != 0); // what plain git says first is no subject
    CHECK(_log_of(context, repository, subjects, 8, {}, {}, 0, 1) == 1 && strcmp(subjects[0], "signed") == 0);
    const char *unshow[] = {"config", "--unset", "log.showSignature"};
    CHECK(_git(root, unshow, PYCO_COUNT_OF(unshow)) == 0);

    // i18n.logOutputEncoding: plain git re-encodes a subject; the library reads UTF-8
    const char *cafe[] = {"commit", "-q", "--allow-empty", "-m", "caf\xc3\xa9"};
    const char *latin[] = {"config", "i18n.logOutputEncoding", "ISO-8859-1"};
    CHECK(_git(root, cafe, PYCO_COUNT_OF(cafe)) == 0 && _git(root, latin, PYCO_COUNT_OF(latin)) == 0);
    CHECK(_git(root, last, PYCO_COUNT_OF(last), said, sizeof(said)) == 0 && strcmp(said, "caf\xe9") == 0);
    CHECK(_log_of(context, repository, subjects, 8, {}, {}, 0, 1) == 1 && strcmp(subjects[0], "caf\xc3\xa9") == 0);
    const char *unlatin[] = {"config", "--unset", "i18n.logOutputEncoding"};
    CHECK(_git(root, unlatin, PYCO_COUNT_OF(unlatin)) == 0);

    // every ref's commits, and in topological order; a revision that is no object name, refused
    const char *ahead[] = {"commit", "-q", "--allow-empty", "-m", "side only"};
    CHECK(_git(root, side, PYCO_COUNT_OF(side)) == 0 && _git(root, ahead, PYCO_COUNT_OF(ahead)) == 0 && _git(root, back, PYCO_COUNT_OF(back)) == 0);
    char many[16][64];
    uint32_t everything = _log_of(context, repository, many, 16, {}, {}, 0, 0, git::LOG_ALL_REFS | git::LOG_TOPOLOGICAL);
    bool side_seen = false;
    for (uint32_t index = 0; index < everything && index < 16; index++)
    {
        side_seen = side_seen || strcmp(many[index], "side only") == 0;
    }
    CHECK(everything != UINT32_MAX && side_seen && _log_of(context, repository, many, 16) == everything - 1);
    // ... pinned to one moment by `log_from`: every ref's tip taken once (main, HEAD, and side), a first page, then side
    // moved by the fixtures' git - which `--all` sees, first shown - and the second page from the same tips: the two
    // pages are the one walk of the unmoved tips, name for name.
    char main_tip[96];
    char side_tip[96];
    CHECK(_object_of(root, "main", main_tip, sizeof(main_tip)) && _object_of(root, "side", side_tip, sizeof(side_tip)));
    const string_t tips[] = {string(main_tip), string(side_tip)};
    char whole_names[16][96];
    char page_names[16][96];
    uint32_t whole = _log_taken(context, git::log_from(context, repository, tips, 2, {}, 0, 0, git::LOG_TOPOLOGICAL), many, 16, whole_names);
    CHECK(whole == everything);
    uint32_t pinned_first = _log_taken(context, git::log_from(context, repository, tips, 2, {}, 0, 3, git::LOG_TOPOLOGICAL), many, 16, page_names);
    const char *later[] = {"commit", "-q", "--allow-empty", "-m", "moved between pages"};
    CHECK(pinned_first == 3 && _git(root, side, PYCO_COUNT_OF(side)) == 0 && _git(root, later, PYCO_COUNT_OF(later)) == 0 && _git(root, back, PYCO_COUNT_OF(back)) == 0);
    CHECK(_log_of(context, repository, many, 16, {}, {}, 0, 0, git::LOG_ALL_REFS | git::LOG_TOPOLOGICAL) == everything + 1); // `--all` sees the move
    uint32_t pinned_second = _log_taken(context, git::log_from(context, repository, tips, 2, {}, 3, 0, git::LOG_TOPOLOGICAL), many, 16, page_names + 3);
    bool same = whole != UINT32_MAX && pinned_first + pinned_second == whole;
    for (uint32_t index = 0; same && index < whole && index < 16; index++)
    {
        same = strcmp(whole_names[index], page_names[index]) == 0;
    }
    CHECK(same);
    // ... refused at the door: no revision, one that is no object name, LOG_ALL_REFS, LOG_FOLLOW, past the maximum.
    const string_t named_head[] = {string("HEAD")};
    CHECK(!handle_is_valid(git::log_from(context, repository, tips, 0).handle) && strstr(error(), "no revision"));
    CHECK(!handle_is_valid(git::log_from(context, repository, named_head, 1).handle) && strstr(error(), "no object name"));
    CHECK(!handle_is_valid(git::log_from(context, repository, tips, 2, {}, 0, 0, git::LOG_ALL_REFS).handle) && strstr(error(), "LOG_ALL_REFS"));
    CHECK(!handle_is_valid(git::log_from(context, repository, tips, 2, string("a.txt"), 0, 0, git::LOG_FOLLOW).handle) && strstr(error(), "LOG_FOLLOW"));
    CHECK(!handle_is_valid(git::log_from(context, repository, tips, git::LOG_REVISIONS_MAXIMUM + 1).handle) && strstr(error(), "LOG_REVISIONS_MAXIMUM"));
    CHECK(!handle_is_valid(git::log(context, repository, string("HEAD")).handle) && strstr(error(), "no object name"));
    CHECK(!handle_is_valid(git::log(context, repository, {}, {}, 0, 0, git::LOG_FOLLOW).handle) && strstr(error(), "give its path"));
    git::close(context, repository);
}

// **A log longer than its limit, streamed**: 600 000 commits written by fast-import, a log of them under a
// command_seconds of 1 running well past a second - its bytes coming the whole time - and answered whole, its parts
// taken as it runs and their bytes let go.
static void test_log_stream()
{
    char root[PATH_MAX];
    _join(root, sizeof(root), g_scratch, "long-history");
    const char *init[] = {"init", "-q", "-b", "main", "--template=", root};
    CHECK(_git(g_scratch, init, PYCO_COUNT_OF(init)) == 0);
    char real[PATH_MAX];
    CHECK(realpath(root, real) != nullptr);
    const uint32_t commits = 600000;
    const char *import[] = {"git", "fast-import", "--quiet"};
    process::spawn_description_t description = {};
    description.arguments = import;
    description.argument_count = PYCO_COUNT_OF(import);
    description.directory = real;
    description.input = process::stream_mode_t::pipe;
    description.input_bytes = 128u << 20;
    process::process_t child = process::spawn(g_processes, description);
    char *stream = allocate_array<char>(g_allocator, 128u << 20);
    size_t length = 0;
    for (uint32_t mark = 1; mark <= commits; mark++)
    {
        char message[32];
        int message_length = snprintf(message, sizeof(message), "commit %u\n", mark);
        length += (size_t)snprintf(stream + length, (128u << 20) - length, "commit refs/heads/main\nmark :%u\ncommitter A <a@example.com> %u +0000\ndata %d\n%s", mark, 1000000000u + mark, message_length, message);
        if (mark > 1)
        {
            length += (size_t)snprintf(stream + length, (128u << 20) - length, "from :%u\n", mark - 1);
        }
        stream[length++] = '\n';
    }
    CHECK(handle_is_valid(child.handle) && process::write(g_processes, child, {stream, (uint32_t)length}));
    free(g_allocator, stream, 128u << 20);
    process::close_input(g_processes, child);
    process::exit_t ending = {};
    CHECK(process::wait(g_processes, child, 120.0, &ending) && ending.code == 0);
    process::release(g_processes, child);

    git::context_t quick = git::create({.allocator = g_allocator, .command_seconds = 1.0});
    git::repository_t repository = git::open(quick, real);
    float64_t began = now();
    char first[1][64];
    uint32_t total = _log_of(quick, repository, first, 1);
    float64_t spent = now() - began;
    CHECK(total == commits && strcmp(first[0], "commit 600000") == 0);
    CHECK(spent > 1.5); // past the limit, and answered: silence ends a stream, not time
    git::close(quick, repository);
    git::destroy(quick);
}

// One commit of a log as a case keeps it: names and numbers copied out of the part, which is let go.
struct _log_row_t
{
    char name[65];
    char subject[64];
    char parents[4][65];
    uint32_t parent_count;
    uint32_t cut;
    int64_t author_time, committer_time;
    int32_t author_zone, committer_zone;
};

// A log request taken whole - parts as it runs, the rest at its end, at most 60 s - into `rows`: -> the commits, or
// UINT32_MAX when it failed or did not end.
static uint32_t _log_rows(git::context_t context, git::request_t asked, _log_row_t *rows, uint32_t capacity)
{
    if (!handle_is_valid(asked.handle))
    {
        return UINT32_MAX;
    }
    uint32_t total = 0;
    bool whole = true;
    bool finished = false;
    float64_t until = now() + 60.0;
    while (whole && !finished && now() < until)
    {
        finished = git::done(context, asked);
        git::log_t part = {};
        whole = finished ? git::take(context, asked, &part) : git::take_part(context, asked, &part);
        for (uint32_t index = 0; index < part.commit_count; index++, total++)
        {
            const git::log_commit_t &commit = part.commits[index];
            if (total < capacity)
            {
                _log_row_t &row = rows[total];
                row = {};
                snprintf(row.name, sizeof(row.name), "%.*s", (int)commit.object_name.length, commit.object_name.data);
                snprintf(row.subject, sizeof(row.subject), "%.*s", (int)commit.subject.length, commit.subject.data);
                row.parent_count = commit.parent_count;
                for (uint32_t parent = 0; parent < commit.parent_count && parent < 4; parent++)
                {
                    snprintf(row.parents[parent], sizeof(row.parents[parent]), "%.*s", (int)commit.parents[parent].length, commit.parents[parent].data);
                }
                row.cut = commit.cut;
                row.author_time = commit.author_time;
                row.committer_time = commit.committer_time;
                row.author_zone = commit.author_zone;
                row.committer_zone = commit.committer_zone;
            }
        }
        git::close(&part);
        thread_sleep(finished ? 0 : 1);
    }
    if (!finished || !whole)
    {
        git::cancel(context, asked);
        return UINT32_MAX;
    }
    return total;
}

// git's one-line answer, its newline taken off: -> true when it ran and said something.
static bool _git_line(const char *root, const char *const *arguments, uint32_t count, char *line, size_t capacity)
{
    line[0] = 0;
    bool ran = _git(root, arguments, count, line, capacity) == 0;
    size_t length = strlen(line);
    while (length && (line[length - 1] == '\n' || line[length - 1] == '\r'))
    {
        line[--length] = 0;
    }
    return ran && length > 0;
}

// **A path's history, its parents rewritten** (history's reader, patch 2): f.txt changed on main and on a side branch,
// the merge taking main's (-X ours) and so the same as its first parent. `log -- f.txt` gives the two commits on main that
// changed it, and the later one's parent is the earlier - the page's own commit, not the commit before it that touched
// only g.txt (git's simplified history, `--parents`); without a path every commit's real parent; and log_from the same.
static void test_log_path_parents(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("path-parents", root, sizeof(root)));
    char f[PATH_MAX];
    char g[PATH_MAX];
    _join(f, sizeof(f), root, "f.txt");
    _join(g, sizeof(g), root, "g.txt");
    const char *side[] = {"switch", "-q", "-c", "side"};
    const char *back[] = {"switch", "-q", "main"};
    const char *merge[] = {"merge", "-q", "--no-edit", "-X", "ours", "side"};
    CHECK(filesystem::write_text(f, "A\n") && _commit_all(root, "A f"));
    CHECK(filesystem::write_text(g, "B\n") && _commit_all(root, "B g"));
    CHECK(_git(root, side, PYCO_COUNT_OF(side)) == 0 && filesystem::write_text(g, "C\n") && _commit_all(root, "C g side") && filesystem::write_text(f, "D\n") && _commit_all(root, "D f side"));
    CHECK(_git(root, back, PYCO_COUNT_OF(back)) == 0 && filesystem::write_text(g, "E\n") && _commit_all(root, "E g main") && filesystem::write_text(f, "F\n") && _commit_all(root, "F f main"));
    CHECK(_git(root, merge, PYCO_COUNT_OF(merge)) == 0 && filesystem::write_text(g, "H\n") && _commit_all(root, "H g"));
    char a[64];
    char e[64];
    const char *name_a[] = {"log", "-1", "--format=%H", "--grep=^A f$"};
    const char *name_e[] = {"log", "-1", "--format=%H", "--grep=^E g main$"};
    CHECK(_git_line(root, name_a, PYCO_COUNT_OF(name_a), a, sizeof(a)) && _git_line(root, name_e, PYCO_COUNT_OF(name_e), e, sizeof(e)));
    git::repository_t repository = git::open(context, root);
    _log_row_t rows[16];
    uint32_t count = _log_rows(context, git::log(context, repository, {}, string("f.txt"), 0, 0, git::LOG_TOPOLOGICAL), rows, PYCO_COUNT_OF(rows));
    CHECK(count == 2 && strcmp(rows[0].subject, "F f main") == 0 && strcmp(rows[1].subject, "A f") == 0);
    if (count == 2)
    {
        CHECK(rows[0].parent_count == 1 && strcmp(rows[0].parents[0], a) == 0 && rows[1].parent_count == 0); // rewritten: the page's own A, not E
    }
    count = _log_rows(context, git::log(context, repository, {}, {}, 0, 0, git::LOG_TOPOLOGICAL), rows, PYCO_COUNT_OF(rows));
    CHECK(count == 9); // first, A to F, the merge and H
    for (uint32_t index = 0; index < count && index < PYCO_COUNT_OF(rows); index++)
    {
        if (strcmp(rows[index].subject, "F f main") == 0)
        {
            CHECK(rows[index].parent_count == 1 && strcmp(rows[index].parents[0], e) == 0); // no path: the real parent
        }
    }
    char head[64];
    const char *head_name[] = {"rev-parse", "HEAD"};
    CHECK(_git_line(root, head_name, PYCO_COUNT_OF(head_name), head, sizeof(head)));
    string_t tips[] = {string(head)};
    count = _log_rows(context, git::log_from(context, repository, tips, 1, string("f.txt"), 0, 0, git::LOG_TOPOLOGICAL), rows, PYCO_COUNT_OF(rows));
    CHECK(count == 2 && count != UINT32_MAX && strcmp(rows[0].parents[0], a) == 0);
    // its graph (history's reader, patch 3): the two commits in one lane, joined - no lane left waiting, nothing cut; and
    // the whole history's, every edge joined, at most two lanes
    const string_t paths[] = {string("f.txt"), {}};
    const uint32_t lanes_at_most[] = {1, 2};
    const uint32_t commit_counts[] = {2, 9};
    for (uint32_t which = 0; which < 2; which++)
    {
        git::request_t asked = git::log(context, repository, {}, paths[which], 0, 0, git::LOG_TOPOLOGICAL);
        float64_t until = now() + 30.0;
        while (handle_is_valid(asked.handle) && !git::done(context, asked) && now() < until)
        {
            thread_sleep(1);
        }
        git::log_t whole = {};
        CHECK(git::take(context, asked, &whole) && whole.commit_count == commit_counts[which]);
        git::graph_row_t graph[16];
        git::graph_state_t lanes = {};
        bool drawn = whole.commit_count <= PYCO_COUNT_OF(graph) && git::graph_rows(whole.commits, whole.commit_count, 40, &lanes, graph, PYCO_COUNT_OF(graph));
        CHECK(drawn && _graph_bits_held(graph, whole.commit_count) && lanes.lane_count == 0);
        uint32_t widest = 0;
        for (uint32_t index = 0; drawn && index < whole.commit_count; index++)
        {
            CHECK(!graph[index].cut && graph[index].column < lanes_at_most[which]);
            uint64_t open = graph[index].above | graph[index].below;
            for (uint32_t lane = 0; lane < git::GRAPH_COLUMNS; lane++)
            {
                widest = (open >> lane) & 1 ? maximum(widest, lane + 1) : widest;
            }
        }
        CHECK(widest <= lanes_at_most[which]);
        git::close(&whole);
    }
    git::close(context, repository);
}

// **A stranger's dates are unknown, never a failure** (history's reader, patch 2): three commits a stranger can push -
// written by hash-object --literally - between two plain ones: an author zone of nine digits, an author date git cannot
// read, a committer time past int64. The log answers all five, each stranger's commit with its bit, time and zone 0, its
// other date whole; the plain ones whole, their zones read (+0530 and -0800).
static void test_log_dates(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("stranger-dates", root, sizeof(root)));
    char tree[64];
    char parent[64];
    const char *tree_of[] = {"rev-parse", "HEAD^{tree}"};
    const char *head_of[] = {"rev-parse", "HEAD"};
    CHECK(_git_line(root, tree_of, PYCO_COUNT_OF(tree_of), tree, sizeof(tree)) && _git_line(root, head_of, PYCO_COUNT_OF(head_of), parent, sizeof(parent)));
    const char *const authors[] = {"1700000000 +123456789", "1700000000 x", "1700000300 +0100"};
    const char *const committers[] = {"1700000000 +0100", "1700000100 +0100", "99999999999999999999 +0100"};
    char object[PATH_MAX];
    _join(object, sizeof(object), g_scratch, "stranger-commit.txt");
    for (uint32_t index = 0; index < 3; index++)
    {
        char body[512];
        snprintf(body, sizeof(body), "tree %s\nparent %s\nauthor A <a@x> %s\ncommitter C <c@x> %s\n\nstranger %u\n", tree, parent, authors[index], committers[index], index);
        CHECK(filesystem::write_text(object, body));
        const char *hash[] = {"hash-object", "-t", "commit", "-w", "--literally", object};
        CHECK(_git_line(root, hash, PYCO_COUNT_OF(hash), parent, sizeof(parent)));
    }
    const char *point[] = {"update-ref", "refs/heads/main", parent};
    const char *reset[] = {"reset", "-q", "--hard", "main"};
    CHECK(_git(root, point, PYCO_COUNT_OF(point)) == 0 && _git(root, reset, PYCO_COUNT_OF(reset)) == 0);
    char path[PATH_MAX];
    _join(path, sizeof(path), root, "file.txt");
    const char *dated[] = {"-c", "user.name=P", "-c", "user.email=p@x", "commit", "-q", "-a", "-m", "after", "--date=1700000500 +0530"};
    CHECK(filesystem::write_text(path, "after\n") && _git(root, dated, PYCO_COUNT_OF(dated)) == 0);
    git::repository_t repository = git::open(context, root);
    _log_row_t rows[8];
    uint32_t count = _log_rows(context, git::log(context, repository), rows, PYCO_COUNT_OF(rows));
    CHECK(count == 5);
    if (count == 5)
    {
        CHECK(strcmp(rows[0].subject, "after") == 0 && rows[0].cut == 0 && rows[0].author_time == 1700000500 && rows[0].author_zone == 330);
        CHECK(strcmp(rows[1].subject, "stranger 2") == 0 && rows[1].cut == git::LOG_UNREAD_COMMITTER_DATE && rows[1].committer_time == 0 && rows[1].committer_zone == 0 && rows[1].author_time == 1700000300 && rows[1].author_zone == 60);
        CHECK(strcmp(rows[2].subject, "stranger 1") == 0 && rows[2].cut == git::LOG_UNREAD_AUTHOR_DATE && rows[2].author_time == 0 && rows[2].author_zone == 0 && rows[2].committer_time == 1700000100 && rows[2].committer_zone == 60);
        CHECK(strcmp(rows[3].subject, "stranger 0") == 0 && rows[3].cut == git::LOG_UNREAD_AUTHOR_DATE && rows[3].author_time == 0 && rows[3].author_zone == 0 && rows[3].committer_time == 1700000000);
        CHECK(strcmp(rows[4].subject, "first") == 0 && rows[4].cut == 0 && rows[4].author_time > 0);
    }
    git::close(context, repository);
}

// **A stranger's dates in a blame** (history's reader, 2b): four commits a stranger can push, each adding a line of
// f.txt - written by hash-object --literally over a tree of their own - with an author zone of nine digits, an author
// date git cannot read, a committer time past int64, and an author zone past +14:00. The blame answers every line, each
// stranger's commit with its bit, its date 0, its other date whole; the first commit's line whole, no bit.
static void test_blame_dates(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("stranger-blame", root, sizeof(root)));
    char parent[64];
    const char *head_of[] = {"rev-parse", "HEAD"};
    CHECK(_git_line(root, head_of, PYCO_COUNT_OF(head_of), parent, sizeof(parent)));
    const char *const authors[] = {"1700000000 +123456789", "1700000000 x", "1700000300 +0100", "1700000400 +1500"};
    const char *const committers[] = {"1700000000 +0100", "1700000100 +0100", "99999999999999999999 +0100", "1700000400 +0100"};
    char file[PATH_MAX];
    char object[PATH_MAX];
    _join(file, sizeof(file), root, "file.txt");
    _join(object, sizeof(object), g_scratch, "stranger-blame-commit.txt");
    char contents[256] = "one\n";
    for (uint32_t index = 0; index < 4; index++)
    {
        size_t used = strlen(contents);
        snprintf(contents + used, sizeof(contents) - used, "line %u\n", index);
        char blob[64];
        char tree[64];
        char cache[128];
        CHECK(filesystem::write_text(file, contents));
        const char *hash_blob[] = {"hash-object", "-w", "file.txt"};
        CHECK(_git_line(root, hash_blob, PYCO_COUNT_OF(hash_blob), blob, sizeof(blob)));
        snprintf(cache, sizeof(cache), "100644,%s,file.txt", blob);
        const char *stage[] = {"update-index", "--add", "--cacheinfo", cache};
        const char *write_tree[] = {"write-tree"};
        CHECK(_git(root, stage, PYCO_COUNT_OF(stage)) == 0 && _git_line(root, write_tree, PYCO_COUNT_OF(write_tree), tree, sizeof(tree)));
        char body[512];
        snprintf(body, sizeof(body), "tree %s\nparent %s\nauthor A <a@x> %s\ncommitter C <c@x> %s\n\nstranger %u\n", tree, parent, authors[index], committers[index], index);
        CHECK(filesystem::write_text(object, body));
        const char *hash_commit[] = {"hash-object", "-t", "commit", "-w", "--literally", object};
        CHECK(_git_line(root, hash_commit, PYCO_COUNT_OF(hash_commit), parent, sizeof(parent)));
    }
    const char *point[] = {"update-ref", "refs/heads/main", parent};
    const char *reset[] = {"reset", "-q", "--hard", "main"};
    CHECK(_git(root, point, PYCO_COUNT_OF(point)) == 0 && _git(root, reset, PYCO_COUNT_OF(reset)) == 0);
    git::repository_t repository = git::open(context, root);
    git::blame_t blame = {};
    CHECK(_blame_of(context, repository, "file.txt", &blame));
    const uint32_t expected[] = {0, git::LOG_UNREAD_AUTHOR_DATE, git::LOG_UNREAD_AUTHOR_DATE, git::LOG_UNREAD_COMMITTER_DATE, git::LOG_UNREAD_AUTHOR_DATE};
    for (uint32_t line = 0; line < 5; line++)
    {
        const git::blame_commit_t *commit = _blamed(blame, line);
        CHECK(commit && commit->unread == expected[line]);
        if (commit && line > 0)
        {
            bool author_unread = expected[line] & git::LOG_UNREAD_AUTHOR_DATE;
            CHECK(author_unread ? (commit->author_time == 0 && commit->author_zone == 0 && commit->committer_time > 0 && commit->committer_zone == 60)
                                : (commit->committer_time == 0 && commit->committer_zone == 0 && commit->author_time == 1700000300 && commit->author_zone == 60));
        }
    }
    git::close(&blame);
    git::close(context, repository);
}

// ---- a history's reads: a commit's files, a file's hunks between two revisions --------------------------------------

// The object name `revision` names (rev-parse), into `name`.
static bool _history_name(const char *root, const char *revision, char *name, size_t capacity)
{
    const char *parse[] = {"rev-parse", "--verify", "--end-of-options", revision};
    return _git_line(root, parse, PYCO_COUNT_OF(parse), name, capacity);
}

// A history for both doors, on _repository's root commit ("first", file.txt): R adding a.txt, b.bin, keep.txt, big.txt; C renaming a.txt to moved.txt
// with one line changed, a file whose name holds a tab and a two-byte letter added, keep.txt made a link (a type change),
// b.bin's bytes changed and big.txt changed near both ends; S on a side branch adding side.txt, M on main adding
// main.txt, and the merge of side into main. -> false where git could not make it.
struct _history_names_t
{
    char first[64], root_commit[64], changed[64], merge[64], merge_first[64]; // `first`: _repository's own root commit, file.txt alone
};
static const char *const _HISTORY_ODD = "odd\tn\xc3\xa9.txt";
static bool _history_made(const char *root, _history_names_t *names)
{
    char a[PATH_MAX], moved[PATH_MAX], bin[PATH_MAX], keep[PATH_MAX], odd[PATH_MAX], big[PATH_MAX], side_file[PATH_MAX], main_file[PATH_MAX];
    _join(a, sizeof(a), root, "a.txt");
    _join(moved, sizeof(moved), root, "moved.txt");
    _join(bin, sizeof(bin), root, "b.bin");
    _join(keep, sizeof(keep), root, "keep.txt");
    _join(odd, sizeof(odd), root, _HISTORY_ODD);
    _join(big, sizeof(big), root, "big.txt");
    _join(side_file, sizeof(side_file), root, "side.txt");
    _join(main_file, sizeof(main_file), root, "main.txt");
    char lines[1024];
    uint32_t at = 0;
    for (uint32_t line = 0; line < 40; line++)
    {
        at += (uint32_t)snprintf(lines + at, sizeof(lines) - at, "big line %02u\n", line);
    }
    const char first_bytes[] = "\x00\x01\x02 binary";
    const char second_bytes[] = "\x00\x09\x08 binary";
    bool made = filesystem::write_text(a, "one\ntwo\nthree\nfour\nfive\nsix\n") && filesystem::write(bin, first_bytes, sizeof(first_bytes)) && filesystem::write_text(keep, "kept\n") &&
                filesystem::write(big, lines, at) && _commit_all(root, "R root");
    made = made && _history_name(root, "HEAD", names->root_commit, sizeof(names->root_commit)) && _history_name(root, "HEAD~1", names->first, sizeof(names->first));
    const char *move[] = {"mv", "a.txt", "moved.txt"};
    made = made && _git(root, move, PYCO_COUNT_OF(move)) == 0 && filesystem::write_text(moved, "one\ntwo\nTHREE\nfour\nfive\nsix\n") && filesystem::write_text(odd, "an odd name\n") &&
           filesystem::write(bin, second_bytes, sizeof(second_bytes));
    made = made && unlink(keep) == 0 && symlink("moved.txt", keep) == 0;
    memcpy(lines + 9, "XX", 2);      // line 00's digits
    memcpy(lines + at - 3, "YY", 2); // line 39's
    made = made && filesystem::write(big, lines, at) && _commit_all(root, "C changed");
    made = made && _history_name(root, "HEAD", names->changed, sizeof(names->changed));
    const char *side[] = {"switch", "-q", "-c", "side"};
    const char *back[] = {"switch", "-q", "main"};
    const char *merge[] = {"merge", "-q", "--no-edit", "side"};
    made = made && _git(root, side, PYCO_COUNT_OF(side)) == 0 && filesystem::write_text(side_file, "side\n") && _commit_all(root, "S side");
    made = made && _git(root, back, PYCO_COUNT_OF(back)) == 0 && filesystem::write_text(main_file, "main\n") && _commit_all(root, "M main");
    made = made && _history_name(root, "HEAD", names->merge_first, sizeof(names->merge_first)) && _git(root, merge, PYCO_COUNT_OF(merge)) == 0 &&
           _history_name(root, "HEAD", names->merge, sizeof(names->merge));
    return made;
}

// `text` holds `part` somewhere.
static bool _history_holds(string_t text, const char *part)
{
    size_t length = strlen(part);
    for (uint32_t at = 0; at + length <= text.length; at++)
    {
        if (memcmp(text.data + at, part, length) == 0)
        {
            return true;
        }
    }
    return false;
}

static bool _commit_changes_of(git::context_t context, git::repository_t repository, const char *commit, const char *parent, git::changes_t *changes)
{
    git::request_t asked = git::commit_changes(context, repository, string(commit), string(parent));
    return handle_is_valid(asked.handle) && git::wait(context, asked, 30.0) && git::take(context, asked, changes);
}

static bool _hunks_between_of(git::context_t context, git::repository_t repository, const char *from, const char *to, const char *path, const char *original, git::hunks_t *hunks)
{
    git::request_t asked = git::hunks_between(context, repository, string(from), string(to), string(path), string(original));
    return handle_is_valid(asked.handle) && git::wait(context, asked, 30.0) && git::take(context, asked, hunks);
}

// **A commit's own files** (history's reads): the root commit against the empty tree, its file added; R against it, four added; C against R - a
// rename with its old path and score, a type change, a binary file modified, a name with a tab and a two-byte letter
// added; the merge against its first parent alone (side.txt, never main.txt); past a lowered entry cap, the first entries
// and `more`; git's output cut at a lowered bound - the whole records before the cut, `more`, never a failure; a revision
// that is not an object name refused before git runs, and plain `changes` never `more`.
static void test_commit_changes(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("commit-changes", root, sizeof(root)));
    _history_names_t names = {};
    CHECK(_history_made(root, &names));
    git::repository_t repository = git::open(context, root);

    git::changes_t changes = {};
    // the root commit (_repository's "first": file.txt) against the empty tree; then R against its parent, four added
    CHECK(_commit_changes_of(context, repository, names.first, "", &changes) && changes.entry_count == 1 && _change_at(changes, "file.txt") && !changes.more);
    CHECK(changes.entry_count == 1 && changes.entries[0].change == git::change_t::added);
    git::close(&changes);
    CHECK(_commit_changes_of(context, repository, names.root_commit, names.first, &changes) && changes.entry_count == 4 && !changes.more);
    for (uint32_t index = 0; index < changes.entry_count; index++)
    {
        CHECK(changes.entries[index].change == git::change_t::added);
    }
    git::close(&changes);

    CHECK(_commit_changes_of(context, repository, names.changed, names.root_commit, &changes) && changes.entry_count == 5 && !changes.more);
    const git::change_entry_t *moved = _change_at(changes, "moved.txt");
    const git::change_entry_t *keep = _change_at(changes, "keep.txt");
    const git::change_entry_t *bin = _change_at(changes, "b.bin");
    const git::change_entry_t *odd = _change_at(changes, _HISTORY_ODD);
    const git::change_entry_t *big = _change_at(changes, "big.txt");
    CHECK(moved && moved->change == git::change_t::renamed && _text_is(moved->original_path, "a.txt") && moved->score > 50);
    CHECK(keep && keep->change == git::change_t::type_changed && keep->modes[1] == 0120000);
    CHECK(bin && bin->change == git::change_t::modified && odd && odd->change == git::change_t::added && big && big->change == git::change_t::modified);
    git::close(&changes);

    CHECK(_commit_changes_of(context, repository, names.merge, names.merge_first, &changes) && changes.entry_count == 1 && _change_at(changes, "side.txt") && !changes.more);
    git::close(&changes);

    // the entry cap, then the output's cut: C's raw records are some 500 bytes, cut at 200
    git::_history_bounds(context, 2, 0, 0);
    CHECK(_commit_changes_of(context, repository, names.changed, names.root_commit, &changes) && changes.entry_count == 2 && changes.more);
    git::close(&changes);
    git::_history_bounds(context, 0, 200, 0);
    CHECK(_commit_changes_of(context, repository, names.changed, names.root_commit, &changes) && changes.more && changes.entry_count >= 1 && changes.entry_count < 5);
    for (uint32_t index = 0; index < changes.entry_count; index++)
    {
        const git::change_entry_t &entry = changes.entries[index];
        CHECK(entry.path.length && (_text_is(entry.path, "b.bin") || _text_is(entry.path, "big.txt") || _text_is(entry.path, "keep.txt") || _text_is(entry.path, "moved.txt") || _text_is(entry.path, _HISTORY_ODD)));
    }
    git::close(&changes);
    git::_history_bounds(context, 0, 0, 0);

    log_set_console(false);
    CHECK(!handle_is_valid(git::commit_changes(context, repository, string("HEAD"), {}).handle) && strstr(error(), "not an object name"));
    CHECK(!handle_is_valid(git::commit_changes(context, repository, string(names.changed), string("--output=x")).handle) && strstr(error(), "not an object name"));
    log_set_console(true);
    CHECK(_changes_of(context, repository, string(names.root_commit), string(names.changed), &changes) && changes.entry_count == 5 && !changes.more);
    git::close(&changes);
    git::close(context, repository);
}

// **One file's hunks between two revisions** (history's reads): a rename asked by both paths - one diff from the old
// name, "rename from" in its header, the changed line its hunk - and by its new path alone, a whole addition; a binary
// file, `binary` with no hunks; the root against the empty tree; the odd name; big.txt's two hunks, then cut at a lowered
// bound inside the second - the first alone, `cut`; every answer `whole_only`, and apply_hunks refusing one; a revision
// that is not an object name refused.
static void test_hunks_between(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("hunks-between", root, sizeof(root)));
    _history_names_t names = {};
    CHECK(_history_made(root, &names));
    git::repository_t repository = git::open(context, root);

    git::hunks_t hunks = {};
    CHECK(_hunks_between_of(context, repository, names.root_commit, names.changed, "moved.txt", "a.txt", &hunks));
    CHECK(hunks.hunk_count == 1 && _history_holds(hunks.header, "rename from a.txt") && hunks.whole_only && !hunks.cut && !hunks.binary);
    CHECK(hunks.hunk_count == 1 && _history_holds(hunks.hunks[0].lines, "-three\n+THREE\n"));
    git::close(&hunks);
    CHECK(_hunks_between_of(context, repository, names.root_commit, names.changed, "moved.txt", "", &hunks) && hunks.hunk_count == 1 && hunks.hunks[0].old_count == 0 && hunks.whole_only);
    git::close(&hunks);
    CHECK(_hunks_between_of(context, repository, names.root_commit, names.changed, "b.bin", "", &hunks) && hunks.binary && hunks.hunk_count == 0);
    git::close(&hunks);
    CHECK(_hunks_between_of(context, repository, "", names.first, "file.txt", "", &hunks) && hunks.hunk_count == 1 && hunks.hunks[0].old_start == 0 && hunks.hunks[0].new_count == 1); // the root against the empty tree
    git::close(&hunks);
    CHECK(_hunks_between_of(context, repository, names.root_commit, names.changed, _HISTORY_ODD, "", &hunks) && hunks.hunk_count == 1 && hunks.hunks[0].new_count == 1);
    git::close(&hunks);

    CHECK(_hunks_between_of(context, repository, names.root_commit, names.changed, "big.txt", "", &hunks) && hunks.hunk_count == 2 && !hunks.cut);
    uint32_t inside_second = hunks.hunk_count == 2 ? (uint32_t)(hunks.hunks[1].lines.data - hunks.header.data) + 4 : 0;
    const uint32_t first[] = {0};
    log_set_console(false);
    CHECK(hunks.hunk_count == 2 && !handle_is_valid(git::apply_hunks(context, repository, hunks, first, 1).handle) && strstr(error(), "staged alone"));
    log_set_console(true);
    git::close(&hunks);
    git::_history_bounds(context, 0, 0, inside_second);
    CHECK(inside_second && _hunks_between_of(context, repository, names.root_commit, names.changed, "big.txt", "", &hunks) && hunks.hunk_count == 1 && hunks.cut);
    CHECK(hunks.hunk_count == 1 && _history_holds(hunks.hunks[0].lines, "+big line XX\n"));
    git::close(&hunks);
    git::_history_bounds(context, 0, 0, 0);

    log_set_console(false);
    CHECK(!handle_is_valid(git::hunks_between(context, repository, string("HEAD~1"), string(names.changed), string("big.txt")).handle) && strstr(error(), "not an object name"));
    CHECK(!handle_is_valid(git::hunks_between(context, repository, string(names.root_commit), string(names.changed), {}).handle) && strstr(error(), "no path"));
    log_set_console(true);
    git::close(context, repository);
}

// **A stranger's commit past every bound** (history's reader, part 1): one commit whose subject is 70 MiB - past the
// stream's COMMAND_OUTPUT_BYTES, so its record could never be whole in what is held - with a 2 MiB body, a 300-byte
// author and mail. The log answers within its time, the one commit read, its fields cut at their caps - and with
// LOG_SUBJECTS, the same commit without its body.
static void test_log_cut(git::context_t context)
{
    char root[PATH_MAX];
    _join(root, sizeof(root), g_scratch, "huge-message");
    const char *init[] = {"init", "-q", "-b", "main", "--template=", root};
    CHECK(_git(g_scratch, init, PYCO_COUNT_OF(init)) == 0);
    char real[PATH_MAX];
    CHECK(realpath(root, real) != nullptr);
    const size_t SUBJECT_PAIRS = 35u << 20; // "x" and 35 Mi of "é": 70 MiB and a byte, every cap mid-sequence
    const size_t BODY = 2u << 20;
    const size_t message_length = 1 + SUBJECT_PAIRS * 2 + 2 + BODY + 1;
    const size_t capacity = message_length + 4096;
    char *stream = allocate_array<char>(g_allocator, capacity);
    char name[301];
    char mail[301];
    memset(name, 'n', 300);
    name[300] = 0;
    memset(mail, 'm', 300);
    mail[300] = 0;
    size_t length = (size_t)snprintf(stream, capacity, "commit refs/heads/main\ncommitter %s <%s> 1000000000 +0000\ndata %zu\nx", name, mail, message_length);
    for (size_t pair = 0; pair < SUBJECT_PAIRS; pair++)
    {
        stream[length++] = (char)0xc3;
        stream[length++] = (char)0xa9;
    }
    stream[length++] = '\n';
    stream[length++] = '\n';
    memset(stream + length, 'b', BODY);
    length += BODY;
    stream[length++] = '\n';
    stream[length++] = '\n';
    const char *import[] = {"git", "fast-import", "--quiet"};
    process::spawn_description_t description = {};
    description.arguments = import;
    description.argument_count = PYCO_COUNT_OF(import);
    description.directory = real;
    description.input = process::stream_mode_t::pipe;
    description.input_bytes = (uint32_t)capacity;
    process::process_t child = process::spawn(g_processes, description);
    CHECK(handle_is_valid(child.handle) && process::write(g_processes, child, {stream, (uint32_t)length}));
    free(g_allocator, stream, capacity);
    process::close_input(g_processes, child);
    process::exit_t ending = {};
    CHECK(process::wait(g_processes, child, 120.0, &ending) && ending.code == 0);
    process::release(g_processes, child);

    git::repository_t repository = git::open(context, real);
    for (uint32_t subjects = 0; subjects < 2; subjects++)
    {
        git::request_t asked = git::log(context, repository, {}, {}, 0, 0, subjects ? git::LOG_SUBJECTS : 0);
        CHECK(handle_is_valid(asked.handle));
        float64_t began = now();
        uint32_t commits = 0;
        git::log_commit_t seen = {};
        bool whole = true;
        bool finished = false;
        char kept[2][8] = {}; // the subject's last two bytes and the body's first, as read
        while (whole && !finished && now() - began < 60.0)
        {
            finished = git::done(context, asked);
            git::log_t part = {};
            whole = finished ? git::take(context, asked, &part) : git::take_part(context, asked, &part);
            for (uint32_t index = 0; index < part.commit_count; index++, commits++)
            {
                seen = part.commits[index];
                seen.subject.data = nullptr; // the part is let go below: only lengths and bytes copied out are kept
                seen.body.data = nullptr;
                if (part.commits[index].subject.length >= 2)
                {
                    memcpy(kept[0], part.commits[index].subject.data + part.commits[index].subject.length - 2, 2);
                }
                if (part.commits[index].body.length)
                {
                    kept[1][0] = part.commits[index].body.data[0];
                }
            }
            git::close(&part);
            thread_sleep(finished ? 0 : 1);
        }
        if (!finished || !whole)
        {
            git::cancel(context, asked);
        }
        printf("  log cut%s: %u commit(s), finished %d, whole %d, %.1f s, subject %u of %llu bytes, body %u of %llu, cut 0x%x\n", subjects ? " (subjects)" : "", commits, finished, whole, now() - began,
               seen.subject.length, (unsigned long long)seen.subject_bytes, seen.body.length, (unsigned long long)seen.body_bytes, seen.cut);
        CHECK(finished && whole && commits == 1);
        CHECK(seen.subject.length == 1023 && seen.subject_bytes == 1 + SUBJECT_PAIRS * 2 && (uint8_t)kept[0][0] == 0xc3 && (uint8_t)kept[0][1] == 0xa9); // "x" and 511 whole "é"
        CHECK(seen.author.length == git::LOG_NAME_BYTES && seen.author_mail.length == git::LOG_NAME_BYTES && seen.committer.length == git::LOG_NAME_BYTES && seen.committer_mail.length == git::LOG_NAME_BYTES);
        uint32_t names = git::LOG_CUT_AUTHOR | git::LOG_CUT_AUTHOR_MAIL | git::LOG_CUT_COMMITTER | git::LOG_CUT_COMMITTER_MAIL | git::LOG_CUT_SUBJECT;
        CHECK(subjects ? (seen.cut == names && seen.body.length == 0 && seen.body_bytes == 0) : (seen.cut == (names | git::LOG_CUT_BODY) && seen.body.length == git::LOG_BODY_BYTES && seen.body_bytes == BODY + 1 && kept[1][0] == 'b'));
    }
    git::close(context, repository);
}

// **Branches, remotes' branches and tags**: a clone with its upstream, a branch ahead and one behind, an upstream gone,
// an annotated tag peeled and a lightweight one, the remote's HEAD naming its branch - the current branch's ahead the
// same as status's - and without REFS_TRACK nothing tracked.
static void test_refs(git::context_t context)
{
    char origin[PATH_MAX];
    CHECK(_repository("refs-origin", origin, sizeof(origin)));
    char path[PATH_MAX];
    _join(path, sizeof(path), origin, "file.txt");
    CHECK(filesystem::write_text(path, "the origin's own\n") && _commit_all(origin, "origin's"));
    const char *gone_branch[] = {"branch", "doomed"};
    CHECK(_git(origin, gone_branch, PYCO_COUNT_OF(gone_branch)) == 0);
    char clone[PATH_MAX];
    _join(clone, sizeof(clone), g_scratch, "refs-clone");
    const char *cloning[] = {"clone", "-q", origin, clone};
    CHECK(_git(g_scratch, cloning, PYCO_COUNT_OF(cloning)) == 0);
    char real[PATH_MAX];
    CHECK(realpath(clone, real) != nullptr);
    const char *doomed[] = {"branch", "-q", "--track", "doomed", "origin/doomed"};
    const char *behind[] = {"branch", "-q", "--track", "behind", "origin/main"};
    const char *reset_behind[] = {"update-ref", "refs/heads/behind", "HEAD~1"};
    const char *ahead[] = {"commit", "-q", "--allow-empty", "-m", "ahead"};
    const char *light[] = {"tag", "light"};
    const char *annotated[] = {"tag", "-a", "v1", "-m", "the first release", "HEAD~1"};
    CHECK(_git(real, doomed, PYCO_COUNT_OF(doomed)) == 0 && _git(real, behind, PYCO_COUNT_OF(behind)) == 0 && _git(real, reset_behind, PYCO_COUNT_OF(reset_behind)) == 0);
    CHECK(_git(real, ahead, PYCO_COUNT_OF(ahead)) == 0 && _git(real, light, PYCO_COUNT_OF(light)) == 0 && _git(real, annotated, PYCO_COUNT_OF(annotated)) == 0);
    const char *delete_doomed[] = {"branch", "-q", "-D", "doomed"};
    const char *prune[] = {"fetch", "-q", "--prune", "origin"};
    CHECK(_git(origin, delete_doomed, PYCO_COUNT_OF(delete_doomed)) == 0 && _git(real, prune, PYCO_COUNT_OF(prune)) == 0);
    char peeled[96];
    CHECK(_object_of(real, "HEAD~1", peeled, sizeof(peeled)));

    git::repository_t repository = git::open(context, real);
    git::request_t asked = git::refs(context, repository, git::REFS_TRACK);
    git::refs_t refs = {};
    CHECK(git::wait(context, asked, 30.0) && git::take(context, asked, &refs));
    const git::ref_t *main_ref = nullptr, *behind_ref = nullptr, *doomed_ref = nullptr, *head_ref = nullptr, *v1 = nullptr, *light_ref = nullptr;
    for (uint32_t index = 0; index < refs.ref_count; index++)
    {
        const git::ref_t *ref = &refs.refs[index];
        main_ref = _text_is(ref->name, "refs/heads/main") ? ref : main_ref;
        behind_ref = _text_is(ref->name, "refs/heads/behind") ? ref : behind_ref;
        doomed_ref = _text_is(ref->name, "refs/heads/doomed") ? ref : doomed_ref;
        head_ref = _text_is(ref->name, "refs/remotes/origin/HEAD") ? ref : head_ref;
        v1 = _text_is(ref->name, "refs/tags/v1") ? ref : v1;
        light_ref = _text_is(ref->name, "refs/tags/light") ? ref : light_ref;
    }
    CHECK(main_ref && main_ref->head && main_ref->tracked && main_ref->ahead == 1 && main_ref->behind == 0 && _text_is(main_ref->upstream, "refs/remotes/origin/main"));
    CHECK(behind_ref && !behind_ref->head && behind_ref->tracked && behind_ref->behind == 1 && behind_ref->ahead == 0);
    CHECK(doomed_ref && doomed_ref->gone && !doomed_ref->tracked);
    CHECK(head_ref && head_ref->kind == git::ref_kind_t::remote && _text_is(head_ref->symbolic, "refs/remotes/origin/main"));
    CHECK(v1 && v1->kind == git::ref_kind_t::tag && _text_is(v1->object_type, "tag") && _text_is(v1->peeled, peeled) && _text_is(v1->subject, "the first release"));
    CHECK(light_ref && light_ref->peeled.length == 0);
    git::status_t status = {};
    CHECK(_status_of(context, real, &status) && main_ref && status.ahead == main_ref->ahead && status.behind == main_ref->behind);
    git::close(&status);
    git::close(&refs);
    asked = git::refs(context, repository);
    CHECK(git::wait(context, asked, 30.0) && git::take(context, asked, &refs));
    bool tracked = false;
    for (uint32_t index = 0; index < refs.ref_count; index++)
    {
        tracked = tracked || refs.refs[index].tracked;
    }
    CHECK(refs.ref_count > 0 && !tracked); // not asked: not walked
    git::close(&refs);
    git::close(context, repository);
}

// A write asked and waited for: -> true when it was done, error() in git's words when not.
static bool _wrote(git::context_t context, git::request_t asked) { return handle_is_valid(asked.handle) && git::wait(context, asked, 60.0) && git::take(context, asked); }

// A program that leaves its mark in `mark` - a line of its arguments - and then does `then`.
static void _marking_program(const char *path, const char *mark, const char *then)
{
    char text[PATH_MAX * 2 + 64];
    snprintf(text, sizeof(text), "#!/bin/sh\necho \"$0 $*\" >> '%s'\n%s\n", mark, then);
    _script(path, text);
}

// Whether `mark` was left, and gone again either way for the next leg.
static bool _marked(const char *mark)
{
    bool left = filesystem::exists(mark);
    if (left)
    {
        filesystem::remove(mark);
    }
    return left;
}

// **A repository's own configuration starts no program**: what a folder the person opened brings in its
// `.git` - and what a name its config gives is searched for - never runs through pyco base's git. Each leg's program
// leaves its mark in the suite's scratch, outside the repository:
// 1. `core.fsmonitor` naming a program the folder ships, at a status;
// 2. a `post-checkout` hook, at a worktree added;
// 3. a bare repository inside a working one, its config naming a work tree elsewhere: opened, it is no work tree -
//    quietly, as any bare repository - so nothing its config names is read;
// 4. the person's own filter driver named by a bare command, `g-clean`, which the repository ships in `bin` with the
//    app's PATH holding `bin`: git's PATH holds the app's absolute entries alone, so the shipped one is never found.
static void test_repository_programs(git::context_t context)
{
    char mark[PATH_MAX];
    _join(mark, sizeof(mark), g_scratch, "repository-program-ran");
    _marked(mark);

    // 1. fsmonitor
    char root[PATH_MAX];
    CHECK(_repository("monitored", root, sizeof(root)));
    char program[PATH_MAX];
    _join(program, sizeof(program), root, "monitor.sh"); // shipped in the folder, named from its root: git runs it by the shell
    _marking_program(program, mark, "exit 1");
    const char *monitor[] = {"config", "core.fsmonitor", "./monitor.sh"};
    CHECK(_git(root, monitor, PYCO_COUNT_OF(monitor)) == 0);
    git::status_t status = {};
    CHECK(_status_of(context, root, &status));
    git::close(&status);
    CHECK(!_marked(mark));

    // 2. a hook, at a worktree added
    CHECK(_repository("hooked", root, sizeof(root)));
    char hook[PATH_MAX];
    _join(hook, sizeof(hook), root, ".git/hooks");
    filesystem::make_directory(hook);
    _join(hook, sizeof(hook), root, ".git/hooks/post-checkout");
    _marking_program(hook, mark, "exit 0");
    git::repository_t repository = git::open(context, root);
    CHECK(git::is_valid(context, repository) && _wrote(context, git::worktree_add(context, repository, string("../hooked-worktree"), {}, string("hooked-branch"))));
    git::close(context, repository);
    CHECK(!_marked(mark));
    // ... and a `NUL` directory in the work tree holding one: where a relative core.hooksPath of "NUL" - Windows' null
    // device's name, which Git for Windows takes as a path from the work tree - would lead
    CHECK(_repository("nul-hooked", root, sizeof(root)));
    _join(hook, sizeof(hook), root, "NUL");
    filesystem::make_directory(hook);
    _join(hook, sizeof(hook), root, "NUL/post-checkout");
    _marking_program(hook, mark, "exit 0");
    repository = git::open(context, root);
    CHECK(git::is_valid(context, repository) && _wrote(context, git::worktree_add(context, repository, string("../nul-hooked-worktree"), {}, string("nul-branch"))));
    git::close(context, repository);
    CHECK(!_marked(mark));

    // 3. an embedded bare repository, made to look like a work tree's: its config could name any program, and git
    //    reads none of it - it is no work tree
    CHECK(_repository("outer", root, sizeof(root)));
    char inner[PATH_MAX];
    _join(inner, sizeof(inner), root, "inner");
    char elsewhere[PATH_MAX];
    _join(elsewhere, sizeof(elsewhere), g_scratch, "inner-work-tree");
    filesystem::make_directory(elsewhere);
    const char *bare[] = {"init", "-q", "--bare", "--template=", inner};
    const char *not_bare[] = {"config", "core.bare", "false"};
    const char *work_tree[] = {"config", "core.worktree", elsewhere};
    CHECK(_git(root, bare, PYCO_COUNT_OF(bare)) == 0 && _git(inner, not_bare, PYCO_COUNT_OF(not_bare)) == 0 && _git(inner, work_tree, PYCO_COUNT_OF(work_tree)) == 0);
    bool no_work_tree = false;
    repository = git::open(context, inner, &no_work_tree);
    bool opened = git::is_valid(context, repository);
    if (opened)
    {
        git::close(context, repository);
    }
    CHECK(!opened && no_work_tree);

    // 4. the person's filter by a bare name, the repository shipping a program of that name where a relative PATH
    //    entry points
    CHECK(_repository("filtered", root, sizeof(root)));
    char shipped[PATH_MAX];
    _join(shipped, sizeof(shipped), root, "bin");
    filesystem::make_directory(shipped);
    _join(shipped, sizeof(shipped), root, "bin/g-clean");
    _marking_program(shipped, mark, "cat");
    char attributes[PATH_MAX];
    _join(attributes, sizeof(attributes), root, ".gitattributes");
    char filtered[PATH_MAX];
    _join(filtered, sizeof(filtered), root, "b.g");
    CHECK(filesystem::write_text(attributes, "*.g filter=g\n") && filesystem::write_text(filtered, "one\n") && _commit_all(root, "filtered"));
    CHECK(filesystem::write_text(filtered, "two\n")); // the same size: only its contents, through the filter, can tell
    struct timeval later[2] = {{2000000000, 0}, {2000000000, 0}};
    CHECK(utimes(filtered, later) == 0);
    char global[PATH_MAX];
    _join(global, sizeof(global), g_scratch, "person.gitconfig");
    CHECK(filesystem::write_text(global, "[filter \"g\"]\n\tclean = g-clean\n"));
    char *path = string_duplicate(g_allocator, getenv("PATH") ? getenv("PATH") : "");
    size_t capacity = strlen(path) + 8;
    char *opened_path = (char *)allocate(g_allocator, capacity);
    snprintf(opened_path, capacity, "bin:%s", path);
    setenv("PATH", opened_path, 1);
    setenv("GIT_CONFIG_GLOBAL", global, 1);
    status = {};
    CHECK(_status_of(context, root, &status));
    git::close(&status);
    setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1); // _isolate's
    setenv("PATH", path, 1);
    free(g_allocator, opened_path, capacity);
    free(g_allocator, path, strlen(path) + 1);
    CHECK(!_marked(mark));
}

// A program's path as a config value git runs through its shell (an upload-pack, a textconv, a monitor): in single
// quotes, since the suite's scratch is under "Application Support" and the shell would split it at the space.
static void _for_shell(char *quoted, size_t capacity, const char *path) { snprintf(quoted, capacity, "'%s'", path); }

// **Trust, fixed at open** (pyco_git D1, D3, G3): a repository whose own config defines a filter driver `x` - its
// smudge a program that leaves a mark - over `*.x`.
// - Opened untrusted (the default): a blob with a path comes as stored, the mark is not left, `stopped` says
//   STOPPED_FILTERS and `trusted` false.
// - With the person's own global `filter.x.smudge` (their program, another mark): theirs runs, never the repository's.
// - Opened trusted: the repository's smudge runs, `stopped` 0.
// - A repository naming no driver: `stopped` 0; one setting core.fsmonitor and extensions.partialClone: those two.
// - One naming more than MAXIMUM_FILTER_DRIVERS: open fails, in words that say so - no handle that would run them.
static void test_trust(git::context_t context)
{
    char mark[PATH_MAX];
    _join(mark, sizeof(mark), g_scratch, "trust-repository-ran");
    char person_mark[PATH_MAX];
    _join(person_mark, sizeof(person_mark), g_scratch, "trust-person-ran");
    _marked(mark);
    _marked(person_mark);
    char root[PATH_MAX];
    CHECK(_repository("trusting", root, sizeof(root)));
    char program[PATH_MAX];
    _join(program, sizeof(program), g_scratch, "trust-smudge.sh");
    _marking_program(program, mark, "tr a-z A-Z");
    char quoted[PATH_MAX + 2];
    _for_shell(quoted, sizeof(quoted), program);
    const char *smudge[] = {"config", "filter.x.smudge", quoted};
    char attributes[PATH_MAX];
    _join(attributes, sizeof(attributes), root, ".gitattributes");
    char filtered[PATH_MAX];
    _join(filtered, sizeof(filtered), root, "a.x");
    CHECK(filesystem::write_text(attributes, "*.x filter=x\n") && filesystem::write_text(filtered, "secret\n") && _commit_all(root, "filtered"));
    CHECK(_git(root, smudge, PYCO_COUNT_OF(smudge)) == 0); // after the commit: the stored bytes are "secret\n"
    char object[96];
    CHECK(_object_of(root, "HEAD:a.x", object, sizeof(object)));

    git::repository_t untrusted = git::open(context, root);
    CHECK(handle_is_valid(untrusted.handle) && !git::trusted(context, untrusted) && git::stopped(context, untrusted) == git::STOPPED_FILTERS);
    git::blob_t blob = {};
    CHECK(_blob_of(context, untrusted, object, &blob, "a.x") && _bytes_are(blob.bytes, "secret\n", 7) && !_marked(mark));
    git::close(&blob);
    git::close(context, untrusted);

    // The person's own driver of the same name is handed back: theirs runs, the repository's does not.
    char person_program[PATH_MAX];
    _join(person_program, sizeof(person_program), g_scratch, "trust-person-smudge.sh");
    _marking_program(person_program, person_mark, "cat");
    char global[PATH_MAX];
    _join(global, sizeof(global), g_scratch, "trust-person.gitconfig");
    char global_text[PATH_MAX * 2];
    snprintf(global_text, sizeof(global_text), "[filter \"x\"]\n\tsmudge = '%s'\n", person_program);
    CHECK(filesystem::write_text(global, global_text));
    setenv("GIT_CONFIG_GLOBAL", global, 1);
    untrusted = git::open(context, root);
    CHECK(_blob_of(context, untrusted, object, &blob, "a.x") && _bytes_are(blob.bytes, "secret\n", 7) && _marked(person_mark) && !_marked(mark));
    git::close(&blob);
    git::close(context, untrusted);
    setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1); // _isolate's

    git::repository_t trusted = git::open(context, root, nullptr, nullptr, {.trusted = true});
    CHECK(git::trusted(context, trusted) && git::stopped(context, trusted) == 0);
    CHECK(_blob_of(context, trusted, object, &blob, "a.x") && _bytes_are(blob.bytes, "SECRET\n", 7) && _marked(mark));
    git::close(&blob);
    git::close(context, trusted);

    char plain[PATH_MAX];
    CHECK(_repository("trusting-plain", plain, sizeof(plain)));
    git::repository_t none = git::open(context, plain);
    CHECK(handle_is_valid(none.handle) && git::stopped(context, none) == 0 && !git::trusted(context, none));
    git::close(context, none);
    const char *monitor[] = {"config", "core.fsmonitor", "true"};
    const char *partial[] = {"config", "extensions.partialClone", "origin"};
    CHECK(_git(plain, monitor, PYCO_COUNT_OF(monitor)) == 0 && _git(plain, partial, PYCO_COUNT_OF(partial)) == 0);
    none = git::open(context, plain);
    CHECK(git::stopped(context, none) == (git::STOPPED_FSMONITOR | git::STOPPED_LAZY_FETCH));
    git::close(context, none);

    char crowded[PATH_MAX];
    CHECK(_repository("trusting-crowded", crowded, sizeof(crowded)));
    for (uint32_t index = 0; index <= git::MAXIMUM_FILTER_DRIVERS; index++)
    {
        char key[48];
        snprintf(key, sizeof(key), "filter.d%u.clean", index);
        const char *driver[] = {"config", key, "cat"};
        CHECK(_git(crowded, driver, PYCO_COUNT_OF(driver)) == 0);
    }
    git::repository_t refused = git::open(context, crowded);
    CHECK(!handle_is_valid(refused.handle) && strstr(error(), "more than 64 filter drivers"));
    git::repository_t crowded_trusted = git::open(context, crowded, nullptr, nullptr, {.trusted = true});
    CHECK(handle_is_valid(crowded_trusted.handle)); // trusted: nothing to neutralise, nothing listed
    git::close(context, crowded_trusted);
}

// **Closing a repository ends what it still runs** (pyco_git D2): a trusted repository whose fsmonitor hook sleeps three
// seconds and then leaves a mark. A status is asked; half a second in, the repository is closed. The status answers at
// once, failed in words ("its repository was closed"), and the hook - git's child - is killed with its group: four
// seconds on, the mark is not there. Trust withdrawn ends what was started under it.
static void test_close_ends(git::context_t context)
{
    char mark[PATH_MAX];
    _join(mark, sizeof(mark), g_scratch, "close-hook-ran");
    _marked(mark);
    char root[PATH_MAX];
    CHECK(_repository("closing", root, sizeof(root)));
    char hook[PATH_MAX];
    _join(hook, sizeof(hook), g_scratch, "close-monitor.sh");
    char text[PATH_MAX * 2];
    snprintf(text, sizeof(text), "#!/bin/sh\nsleep 3\necho late >> '%s'\n", mark);
    _script(hook, text);
    char quoted[PATH_MAX + 2];
    _for_shell(quoted, sizeof(quoted), hook);
    const char *monitor[] = {"config", "core.fsmonitor", quoted};
    CHECK(_git(root, monitor, PYCO_COUNT_OF(monitor)) == 0);
    git::repository_t repository = git::open(context, root, nullptr, nullptr, {.trusted = true});
    git::request_t asked = git::status(context, repository);
    CHECK(handle_is_valid(asked.handle) && !git::wait(context, asked, 0.5)); // the hook holds it
    git::close(context, repository);
    CHECK(git::done(context, asked));
    git::status_t status = {};
    CHECK(!git::take(context, asked, &status) && strstr(error(), "its repository was closed"));
    git::close(&status);
    sleep(4);
    CHECK(!_marked(mark));
}

// `git diff -p`'s text through the parser, as git's output would come: owned by the answer when it parses.
static bool _parse_hunks(const char *patch, git::hunks_t *hunks, char *words, size_t capacity, git::side_t side = git::side_t::unstaged)
{
    uint32_t length = (uint32_t)strlen(patch);
    char *text = (char *)allocate(g_allocator, (size_t)length + 1, 1);
    memcpy(text, patch, (size_t)length + 1);
    bool parsed = git::_hunks_parse(g_allocator, text, length, side, hunks, words, capacity);
    if (!parsed)
    {
        free(g_allocator, text, (size_t)length + 1);
    }
    return parsed;
}

// **One file's `git diff -p`, read** (pyco_git A): its header and hunks - git's counts, a count left out as 1, an empty
// line as a blank context, a "\" line after the line it speaks of; nothing for no change. `whole_only` for each kind
// whose hunk cannot be staged alone: a new and a deleted file, a submodule's mode, a binary file, a conflict's
// "diff --cc" and its "* Unmerged path". Refused in words: a second file, a count past the lines, a line of another
// kind inside a hunk or after its counts, a "\" line with nothing before it, an "@@" line not git's, a line before
// any header, an output cut inside a line.
static void test_hunks_rules()
{
    char words[256];
    git::hunks_t hunks = {};
    const char *two = "diff --git a/f.txt b/f.txt\nindex 1111111..2222222 100644\n--- a/f.txt\n+++ b/f.txt\n"
                      "@@ -1,3 +1,4 @@ heading\n one\n-two\n+TWO\n+more\n three\n"
                      "@@ -10 +11 @@\n-ten\n+TEN\n\\ No newline at end of file\n";
    CHECK(_parse_hunks(two, &hunks, words, sizeof(words)) && hunks.hunk_count == 2 && !hunks.whole_only && !hunks.binary);
    CHECK(hunks.hunk_count == 2 && hunks.hunks[0].old_start == 1 && hunks.hunks[0].old_count == 3 && hunks.hunks[0].new_start == 1 && hunks.hunks[0].new_count == 4);
    CHECK(hunks.hunk_count == 2 && hunks.hunks[1].old_start == 10 && hunks.hunks[1].old_count == 1 && hunks.hunks[1].new_start == 11 && hunks.hunks[1].new_count == 1);
    CHECK(hunks.hunk_count == 2 && _text_is(hunks.hunks[1].lines, "-ten\n+TEN\n\\ No newline at end of file\n"));
    CHECK(_text_is(hunks.header, "diff --git a/f.txt b/f.txt\nindex 1111111..2222222 100644\n--- a/f.txt\n+++ b/f.txt\n"));
    git::close(&hunks);
    // An empty line a blank context's (diff.suppressBlankEmpty), and nothing for no change.
    CHECK(_parse_hunks("diff --git a/f b/f\n--- a/f\n+++ b/f\n@@ -1,3 +1,3 @@\n a\n\n-b\n+B\n", &hunks, words, sizeof(words)) && hunks.hunk_count == 1);
    git::close(&hunks);
    CHECK(_parse_hunks("", &hunks, words, sizeof(words)) && hunks.hunk_count == 0 && !hunks.header.length && !hunks.whole_only);
    git::close(&hunks);
    // Each kind staged whole.
    const char *const whole[] = {
        "diff --git a/n b/n\nnew file mode 100644\nindex 0000000..1111111\n--- /dev/null\n+++ b/n\n@@ -0,0 +1 @@\n+n\n",
        "diff --git a/d b/d\ndeleted file mode 100644\nindex 1111111..0000000\n--- a/d\n+++ /dev/null\n@@ -1 +0,0 @@\n-d\n",
        "diff --git a/s b/s\nindex 1111111..2222222 160000\n--- a/s\n+++ b/s\n@@ -1 +1 @@\n-Subproject commit 1111111\n+Subproject commit 2222222\n",
        "diff --git a/b.bin b/b.bin\nindex 1111111..2222222 100644\nBinary files a/b.bin and b/b.bin differ\n",
        "diff --cc c.txt\nindex 1111111,2222222..0000000\n--- a/c.txt\n+++ b/c.txt\n@@@ -1,1 -1,1 +1,5 @@@\n++<<<<<<< HEAD\n + ours\n",
        "* Unmerged path c.txt\n",
        "* Unmerged path c.txt\ndiff --cc c.txt\nindex 1111111,2222222..0000000\n",
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(whole); index++)
    {
        CHECK(_parse_hunks(whole[index], &hunks, words, sizeof(words)) && hunks.whole_only);
        git::close(&hunks);
    }
    CHECK(_parse_hunks(whole[3], &hunks, words, sizeof(words)) && hunks.binary && hunks.hunk_count == 0);
    git::close(&hunks);
    // Refused, each in words.
    struct refused_t
    {
        const char *patch;
        const char *said;
    };
    const refused_t refusals[] = {
        {"diff --git a/a b/a\n--- a/a\n+++ b/a\n@@ -1 +1 @@\n-a\n+A\ndiff --git a/b b/b\n--- a/b\n+++ b/b\n@@ -1 +1 @@\n-b\n+B\n", "more than one file"},
        {"* Unmerged path a\ndiff --git a/b b/b\n--- a/b\n+++ b/b\n", "more than one file"},
        {"diff --git a/a b/a\n--- a/a\n+++ b/a\n@@ -1,2 +1,2 @@\n-a\n+A\n", "fewer lines than its counts"},
        {"diff --git a/a b/a\n--- a/a\n+++ b/a\n@@ -1 +1 @@\n-a\n?\n+A\n", "another kind"},
        {"diff --git a/a b/a\n--- a/a\n+++ b/a\n@@ -1 +1 @@\n-a\n+A\n+B\n", "no hunk's"},
        {"diff --git a/a b/a\n--- a/a\n+++ b/a\n@@ -1 +1 @@\n\\ No newline at end of file\n-a\n+A\n", "no line before it"},
        {"diff --git a/a b/a\n--- a/a\n+++ b/a\n@@ -1 +1 @\n-a\n+A\n", "not git's"},
        {"diff --git a/a b/a\n--- a/a\n+++ b/a\n@@ -1,99999999999 +1 @@\n-a\n+A\n", "not git's"},
        {"@@ -1 +1 @@\n-a\n+A\n", "before its file's"},
        {"diff --git a/a b/a\n--- a/a\n+++ b/a\n@@ -1 +1 @@\n-a\n+A", "cut short"},
    };
    for (uint32_t index = 0; index < PYCO_COUNT_OF(refusals); index++)
    {
        bool parsed = _parse_hunks(refusals[index].patch, &hunks, words, sizeof(words));
        CHECK(!parsed && strstr(words, refusals[index].said));
        if (parsed)
        {
            printf("FAIL refusal %u parsed\n", index);
        }
        git::close(&hunks);
    }
}

// Twenty lines, "line01" to "line20", with line 2 made three lines and line 18 another - two hunks apart, the first
// changing the count - each ended by `ending`.
static bool _twenty_lines(const char *root, const char *name, bool changed, const char *ending = "\n")
{
    char text[1024];
    uint32_t at = 0;
    for (uint32_t line = 1; line <= 20; line++)
    {
        if (changed && line == 2)
        {
            at += (uint32_t)snprintf(text + at, sizeof(text) - at, "TWO-a%sTWO-b%sTWO-c%s", ending, ending, ending);
        }
        else if (changed && line == 18)
        {
            at += (uint32_t)snprintf(text + at, sizeof(text) - at, "EIGHTEEN%s", ending);
        }
        else
        {
            at += (uint32_t)snprintf(text + at, sizeof(text) - at, "line%02u%s", line, ending);
        }
    }
    char path[PATH_MAX];
    _join(path, sizeof(path), root, name);
    return filesystem::write(path, text, at);
}

static bool _hunks_of(git::context_t context, git::repository_t repository, const char *path, git::side_t side, git::hunks_t *hunks)
{
    git::request_t asked = git::hunks(context, repository, string(path), side);
    return handle_is_valid(asked.handle) && git::wait(context, asked, 30.0) && git::take(context, asked, hunks);
}

// The index's bytes of `path` (`git show :<path>`), its lines joined by '|'.
static bool _index_text(const char *root, const char *path, char *text, size_t capacity)
{
    char spec[PATH_MAX];
    snprintf(spec, sizeof(spec), ":%s", path);
    const char *show[] = {"show", spec};
    return _git_lines(root, show, PYCO_COUNT_OF(show), text, capacity) == 0;
}

// **The index written** (pyco_git A), on a trusted handle:
// - `hunks` both sides: two hunks of a twenty-line file, the first changing the count;
// - the second hunk alone staged (its new side's start moved by the first left out), then taken back out; both
//   staged, then the second alone unstaged (its old side's start moved) - the index read back each time;
// - a patch that no longer applies, the index moved behind it by the person's own git: refused in git's words
//   ("patch failed: <path>:<line>"), the index's entry as it was;
// - core.autocrlf: a CRLF file's hunk staged, the index holding its stored LF bytes;
// - whole-only kinds from git itself - a new file staged, a deleted file, a binary file - and apply_hunks refusing them;
// - stage and unstage of paths: two at once, a deletion staged, and unstage before the first commit;
// - the doors' refusals; a folder's hunks refused in words;
// - an untrusted handle: every write refused in words, `hunks` still read.
static void test_index_writes(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("index-writes", root, sizeof(root)));
    CHECK(_twenty_lines(root, "lines.txt", false) && _commit_all(root, "twenty"));
    CHECK(_twenty_lines(root, "lines.txt", true));
    git::repository_t repository = git::open(context, root, nullptr, nullptr, {.trusted = true});
    CHECK(git::is_valid(context, repository));
    char text[4096];

    // Both hunks seen; the second alone staged.
    git::hunks_t unstaged = {};
    CHECK(_hunks_of(context, repository, "lines.txt", git::side_t::unstaged, &unstaged) && unstaged.hunk_count == 2 && !unstaged.whole_only);
    CHECK(unstaged.hunk_count == 2 && unstaged.hunks[0].old_count + 2 == unstaged.hunks[0].new_count);
    uint32_t second[] = {1};
    CHECK(_wrote(context, git::apply_hunks(context, repository, unstaged, second, 1)));
    git::close(&unstaged);
    CHECK(_index_text(root, "lines.txt", text, sizeof(text)) && strstr(text, "|EIGHTEEN|") && !strstr(text, "TWO-a") && strstr(text, "|line02|"));
    git::status_t status = {};
    CHECK(_status_kept(context, repository, string("lines.txt"), git::untracked_t::none, &status) && status.entry_count == 1 && status.entries[0].staged == git::change_t::modified && status.entries[0].unstaged == git::change_t::modified);
    git::close(&status);

    // Taken back out: the index as HEAD has it.
    git::hunks_t staged = {};
    CHECK(_hunks_of(context, repository, "lines.txt", git::side_t::staged, &staged) && staged.hunk_count == 1);
    uint32_t first[] = {0};
    CHECK(_wrote(context, git::apply_hunks(context, repository, staged, first, 1)));
    git::close(&staged);
    const char *quiet[] = {"diff", "--cached", "--quiet"};
    CHECK(_git(root, quiet, PYCO_COUNT_OF(quiet)) == 0);

    // Both staged, then the second alone unstaged: the first stays.
    CHECK(_hunks_of(context, repository, "lines.txt", git::side_t::unstaged, &unstaged) && unstaged.hunk_count == 2);
    uint32_t both[] = {0, 1};
    CHECK(_wrote(context, git::apply_hunks(context, repository, unstaged, both, 2)));
    git::close(&unstaged);
    CHECK(_hunks_of(context, repository, "lines.txt", git::side_t::staged, &staged) && staged.hunk_count == 2);
    CHECK(_wrote(context, git::apply_hunks(context, repository, staged, second, 1)));
    git::close(&staged);
    CHECK(_index_text(root, "lines.txt", text, sizeof(text)) && strstr(text, "|TWO-a|TWO-b|TWO-c|") && !strstr(text, "EIGHTEEN") && strstr(text, "|line18|"));

    // A patch that no longer applies: the person staged the whole file in their own git meanwhile.
    CHECK(_hunks_of(context, repository, "lines.txt", git::side_t::unstaged, &unstaged) && unstaged.hunk_count == 1);
    const char *add_all[] = {"add", "lines.txt"};
    CHECK(_git(root, add_all, PYCO_COUNT_OF(add_all)) == 0);
    char before[256], after[256];
    const char *entry[] = {"ls-files", "-s", "lines.txt"};
    CHECK(_git(root, entry, PYCO_COUNT_OF(entry), before, sizeof(before)) == 0);
    CHECK(!_wrote(context, git::apply_hunks(context, repository, unstaged, first, 1)) && strstr(error(), "patch failed: lines.txt:"));
    CHECK(_git(root, entry, PYCO_COUNT_OF(entry), after, sizeof(after)) == 0 && strcmp(before, after) == 0 && strlen(before) > 40);
    git::close(&unstaged);

    // The doors' own refusals, and a folder's hunks refused in words.
    const char *reset[] = {"reset", "-q"};
    CHECK(_git(root, reset, PYCO_COUNT_OF(reset)) == 0); // the person's whole-file stage taken back: two hunks again
    CHECK(_hunks_of(context, repository, "lines.txt", git::side_t::unstaged, &unstaged) && unstaged.hunk_count == 2);
    uint32_t backwards[] = {1, 0};
    uint32_t past[] = {2};
    CHECK(!handle_is_valid(git::apply_hunks(context, repository, unstaged, backwards, 2).handle) && strstr(error(), "out of order"));
    CHECK(!handle_is_valid(git::apply_hunks(context, repository, unstaged, past, 1).handle) && strstr(error(), "past the answer's"));
    CHECK(!handle_is_valid(git::apply_hunks(context, repository, unstaged, first, 0).handle) && strstr(error(), "no hunk chosen"));
    git::close(&unstaged);
    CHECK(!handle_is_valid(git::hunks(context, repository, {}).handle) && strstr(error(), "no path"));
    CHECK(!handle_is_valid(git::hunks(context, repository, string_t{"a\0b", 3}).handle) && strstr(error(), "zero byte"));
    char folder[PATH_MAX];
    _join(folder, sizeof(folder), root, "sub");
    filesystem::make_directory(folder);
    CHECK(_twenty_lines(folder, "x.txt", false) && _twenty_lines(folder, "y.txt", false) && _commit_all(root, "sub"));
    CHECK(_twenty_lines(folder, "x.txt", true) && _twenty_lines(folder, "y.txt", true));
    git::request_t asked = git::hunks(context, repository, string("sub"));
    CHECK(handle_is_valid(asked.handle) && git::wait(context, asked, 30.0) && !git::take(context, asked, &unstaged) && strstr(error(), "more than one file"));
    git::close(&unstaged);
    string_t none[] = {string("")};
    string_t zero[] = {string_t{"a\0b", 3}};
    CHECK(!handle_is_valid(git::stage(context, repository, none, 0).handle) && strstr(error(), "no path"));
    CHECK(!handle_is_valid(git::stage(context, repository, none, 1).handle) && strstr(error(), "an empty path"));
    CHECK(!handle_is_valid(git::unstage(context, repository, zero, 1).handle) && strstr(error(), "zero byte"));

    // Paths whole: two at once, then unstaged; a deletion staged.
    string_t pair[] = {string("sub/x.txt"), string("sub/y.txt")};
    CHECK(_wrote(context, git::stage(context, repository, pair, 2)));
    const char *names[] = {"diff", "--cached", "--name-only"};
    CHECK(_git_lines(root, names, PYCO_COUNT_OF(names), text, sizeof(text)) == 0 && strcmp(text, "sub/x.txt|sub/y.txt|") == 0);
    CHECK(_wrote(context, git::unstage(context, repository, pair, 2)));
    CHECK(_git(root, quiet, PYCO_COUNT_OF(quiet)) == 0);
    char gone[PATH_MAX];
    _join(gone, sizeof(gone), root, "file.txt");
    CHECK(unlink(gone) == 0);
    git::hunks_t deleted = {};
    CHECK(_hunks_of(context, repository, "file.txt", git::side_t::unstaged, &deleted) && deleted.whole_only);
    CHECK(!handle_is_valid(git::apply_hunks(context, repository, deleted, first, 1).handle) && strstr(error(), "cannot be staged alone"));
    git::close(&deleted);
    string_t removed[] = {string("file.txt")};
    CHECK(_wrote(context, git::stage(context, repository, removed, 1)));
    const char *status_of_removed[] = {"diff", "--cached", "--name-status"};
    CHECK(_git_lines(root, status_of_removed, PYCO_COUNT_OF(status_of_removed), text, sizeof(text)) == 0 && strcmp(text, "D\tfile.txt|") == 0);
    CHECK(_wrote(context, git::unstage(context, repository, removed, 1)));

    // Whole-only kinds from git: a new file staged, a binary file.
    char made[PATH_MAX];
    _join(made, sizeof(made), root, "new.txt");
    CHECK(filesystem::write_text(made, "new\n"));
    string_t added[] = {string("new.txt")};
    CHECK(_wrote(context, git::stage(context, repository, added, 1)));
    git::hunks_t fresh = {};
    CHECK(_hunks_of(context, repository, "new.txt", git::side_t::staged, &fresh) && fresh.whole_only && !fresh.binary);
    git::close(&fresh);
    _join(made, sizeof(made), root, "data.bin");
    const char binary_bytes[] = {'a', 0, 'b', 0, 'c'};
    CHECK(filesystem::write(made, binary_bytes, sizeof(binary_bytes)));
    string_t binary_path[] = {string("data.bin")};
    CHECK(_wrote(context, git::stage(context, repository, binary_path, 1)) && _commit_all(root, "binary"));
    const char other_bytes[] = {'a', 0, 'B', 0, 'c'};
    CHECK(filesystem::write(made, other_bytes, sizeof(other_bytes)));
    CHECK(_hunks_of(context, repository, "data.bin", git::side_t::unstaged, &fresh) && fresh.whole_only && fresh.binary && fresh.hunk_count == 0);
    git::close(&fresh);

    // core.autocrlf: the work tree's CRLF, the index's LF - a hunk staged in the stored form.
    const char *crlf[] = {"config", "core.autocrlf", "true"};
    CHECK(_git(root, crlf, PYCO_COUNT_OF(crlf)) == 0);
    CHECK(_twenty_lines(root, "crlf.txt", false, "\r\n") && _commit_all(root, "crlf"));
    CHECK(_index_text(root, "crlf.txt", text, sizeof(text)) && !strchr(text, '\r'));
    CHECK(_twenty_lines(root, "crlf.txt", true, "\r\n"));
    git::close(context, repository);
    repository = git::open(context, root, nullptr, nullptr, {.trusted = true});
    git::hunks_t converted = {};
    CHECK(_hunks_of(context, repository, "crlf.txt", git::side_t::unstaged, &converted) && converted.hunk_count == 2);
    CHECK(converted.hunk_count == 2 && !memchr(converted.hunks[0].lines.data, '\r', converted.hunks[0].lines.length));
    CHECK(_wrote(context, git::apply_hunks(context, repository, converted, first, 1)));
    git::close(&converted);
    CHECK(_index_text(root, "crlf.txt", text, sizeof(text)) && strstr(text, "|TWO-a|TWO-b|TWO-c|") && !strstr(text, "EIGHTEEN") && !strchr(text, '\r'));
    git::close(context, repository);

    // Untrusted: every write refused in words, git never started; hunks read. lines.txt, committed changed with the
    // binary file, written back as it was: two hunks again.
    CHECK(_twenty_lines(root, "lines.txt", false));
    git::repository_t untrusted = git::open(context, root);
    CHECK(git::is_valid(context, untrusted) && !git::trusted(context, untrusted));
    CHECK(_hunks_of(context, untrusted, "lines.txt", git::side_t::unstaged, &unstaged) && unstaged.hunk_count == 2);
    CHECK(!handle_is_valid(git::apply_hunks(context, untrusted, unstaged, first, 1).handle) && strstr(error(), "not trusted"));
    git::close(&unstaged);
    CHECK(!handle_is_valid(git::stage(context, untrusted, pair, 2).handle) && strstr(error(), "not trusted"));
    CHECK(!handle_is_valid(git::unstage(context, untrusted, pair, 2).handle) && strstr(error(), "not trusted"));
    git::close(context, untrusted);
    // Nothing staged by the refusals: the index holds crlf.txt's hunk alone.
    CHECK(_git_lines(root, names, PYCO_COUNT_OF(names), text, sizeof(text)) == 0 && strcmp(text, "crlf.txt|") == 0);

    // Before the first commit: a file added, then unstaged.
    char unborn[PATH_MAX];
    _join(unborn, sizeof(unborn), g_scratch, "index-unborn");
    const char *init[] = {"init", "-q", "-b", "main", "--template=", unborn};
    CHECK(_git(g_scratch, init, PYCO_COUNT_OF(init)) == 0);
    _join(made, sizeof(made), unborn, "first.txt");
    CHECK(filesystem::write_text(made, "first\n"));
    const char *add_first[] = {"add", "first.txt"};
    CHECK(_git(unborn, add_first, PYCO_COUNT_OF(add_first)) == 0);
    git::repository_t fresh_repository = git::open(context, unborn, nullptr, nullptr, {.trusted = true});
    CHECK(_hunks_of(context, fresh_repository, "first.txt", git::side_t::staged, &fresh) && fresh.whole_only);
    git::close(&fresh);
    string_t first_path[] = {string("first.txt")};
    CHECK(_wrote(context, git::unstage(context, fresh_repository, first_path, 1)));
    const char *listed[] = {"ls-files"};
    CHECK(_git_lines(unborn, listed, PYCO_COUNT_OF(listed), text, sizeof(text)) == 0 && text[0] == 0);
    git::close(context, fresh_repository);
}

// Line `index` of a hunk's lines (split at '\n') is `wanted`, its '\n' left off.
static bool _hunk_line_is(const git::hunk_t &hunk, uint32_t index, const char *wanted)
{
    uint32_t offset = 0;
    for (uint32_t line = 0; offset < hunk.lines.length; line++)
    {
        const char *start = hunk.lines.data + offset;
        const char *end = (const char *)memchr(start, '\n', hunk.lines.length - offset);
        uint32_t length = end ? (uint32_t)(end - start) : hunk.lines.length - offset;
        if (line == index)
        {
            return length == strlen(wanted) && memcmp(start, wanted, length) == 0;
        }
        offset += length + 1;
    }
    return false;
}

// **Lines of hunks staged and unstaged** (apply_lines), on the twenty-line file's two hunks:
// - one '+' of three staged alone: the '-' it replaced stays too (git's own outcome); one '-' alone: its '+'s left out;
// - lines of both hunks at once, the second hunk's start moved by what the first no longer adds;
// - every '-' and '+' of both hunks chosen: the index apply_hunks of both gives, blob for blob;
// - one '+' of a staged hunk unstaged: the others stay staged;
// - a file whose last line has no newline: the newline staged with its line, and refused when split from it;
// - every refusal in words with the index as it was; an untrusted handle refused.
static void test_index_line_writes(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("index-line-writes", root, sizeof(root)));
    CHECK(_twenty_lines(root, "lines.txt", false) && _commit_all(root, "twenty"));
    CHECK(_twenty_lines(root, "lines.txt", true));
    git::repository_t repository = git::open(context, root, nullptr, nullptr, {.trusted = true});
    CHECK(git::is_valid(context, repository));
    char text[4096];
    const char *reset[] = {"reset", "-q"};
    const char *quiet[] = {"diff", "--cached", "--quiet"};

    // The hunks' lines where the choices below expect them.
    git::hunks_t unstaged = {};
    CHECK(_hunks_of(context, repository, "lines.txt", git::side_t::unstaged, &unstaged) && unstaged.hunk_count == 2);
    if (unstaged.hunk_count != 2)
    {
        git::close(&unstaged);
        git::close(context, repository);
        return;
    }
    CHECK(_hunk_line_is(unstaged.hunks[0], 1, "-line02") && _hunk_line_is(unstaged.hunks[0], 2, "+TWO-a") && _hunk_line_is(unstaged.hunks[0], 3, "+TWO-b") && _hunk_line_is(unstaged.hunks[0], 4, "+TWO-c"));
    CHECK(_hunk_line_is(unstaged.hunks[1], 3, "-line18") && _hunk_line_is(unstaged.hunks[1], 4, "+EIGHTEEN") && _hunk_line_is(unstaged.hunks[1], 2, " line17"));

    // One '+' alone: the line it would replace stays beside it.
    uint32_t two_b[] = {3};
    git::line_choice_t add_one[] = {{0, two_b, 1}};
    CHECK(_wrote(context, git::apply_lines(context, repository, unstaged, add_one, 1)));
    CHECK(_index_text(root, "lines.txt", text, sizeof(text)) && strstr(text, "line01|line02|TWO-b|line03|") && !strstr(text, "TWO-a") && !strstr(text, "TWO-c") && strstr(text, "|line18|"));
    CHECK(_git(root, reset, PYCO_COUNT_OF(reset)) == 0);

    // One '-' alone: the line goes, its '+'s are left out.
    uint32_t line02[] = {1};
    git::line_choice_t remove_one[] = {{0, line02, 1}};
    CHECK(_wrote(context, git::apply_lines(context, repository, unstaged, remove_one, 1)));
    CHECK(_index_text(root, "lines.txt", text, sizeof(text)) && strstr(text, "line01|line03|") && !strstr(text, "TWO") && !strstr(text, "line02"));
    CHECK(_git(root, reset, PYCO_COUNT_OF(reset)) == 0);

    // Lines of both hunks: the second's start moved by the one line the first now adds (it would have added two).
    uint32_t two_a[] = {2};
    uint32_t line18[] = {3};
    git::line_choice_t across[] = {{0, two_a, 1}, {1, line18, 1}};
    CHECK(_wrote(context, git::apply_lines(context, repository, unstaged, across, 2)));
    CHECK(_index_text(root, "lines.txt", text, sizeof(text)) && strstr(text, "line01|line02|TWO-a|line03|") && strstr(text, "|line17|line19|") && !strstr(text, "EIGHTEEN"));
    CHECK(_git(root, reset, PYCO_COUNT_OF(reset)) == 0);

    // Every '-' and '+' of both hunks: blob for blob what apply_hunks of both stages.
    uint32_t all_first[] = {1, 2, 3, 4};
    uint32_t all_second[] = {3, 4};
    git::line_choice_t every[] = {{0, all_first, 4}, {1, all_second, 2}};
    const char *entry[] = {"ls-files", "-s", "lines.txt"};
    char by_lines[256], by_hunks[256];
    CHECK(_wrote(context, git::apply_lines(context, repository, unstaged, every, 2)));
    CHECK(_git(root, entry, PYCO_COUNT_OF(entry), by_lines, sizeof(by_lines)) == 0);
    CHECK(_git(root, reset, PYCO_COUNT_OF(reset)) == 0);
    uint32_t both[] = {0, 1};
    CHECK(_wrote(context, git::apply_hunks(context, repository, unstaged, both, 2)));
    CHECK(_git(root, entry, PYCO_COUNT_OF(entry), by_hunks, sizeof(by_hunks)) == 0);
    CHECK(strlen(by_lines) > 40 && strcmp(by_lines, by_hunks) == 0);
    CHECK(_git(root, reset, PYCO_COUNT_OF(reset)) == 0);

    // The refusals, each in words, nothing started, the index as HEAD has it.
    uint32_t backwards_lines[] = {3, 2};
    uint32_t twice[] = {2, 2};
    uint32_t past_line[] = {99};
    uint32_t context_line[] = {0};
    git::line_choice_t empty_choice[] = {{0, two_b, 0}};
    git::line_choice_t hunk_past[] = {{2, two_b, 1}};
    git::line_choice_t hunks_backwards[] = {{1, line18, 1}, {0, two_a, 1}};
    git::line_choice_t lines_backwards[] = {{0, backwards_lines, 2}};
    git::line_choice_t lines_twice[] = {{0, twice, 2}};
    git::line_choice_t line_past[] = {{0, past_line, 1}};
    git::line_choice_t context_chosen[] = {{0, context_line, 1}};
    CHECK(!handle_is_valid(git::apply_lines(context, repository, unstaged, add_one, 0).handle) && strstr(error(), "no line chosen"));
    CHECK(!handle_is_valid(git::apply_lines(context, repository, unstaged, empty_choice, 1).handle) && strstr(error(), "no line chosen"));
    CHECK(!handle_is_valid(git::apply_lines(context, repository, unstaged, hunk_past, 1).handle) && strstr(error(), "past the answer's"));
    CHECK(!handle_is_valid(git::apply_lines(context, repository, unstaged, hunks_backwards, 2).handle) && strstr(error(), "out of order"));
    CHECK(!handle_is_valid(git::apply_lines(context, repository, unstaged, lines_backwards, 1).handle) && strstr(error(), "lines chosen out of order"));
    CHECK(!handle_is_valid(git::apply_lines(context, repository, unstaged, lines_twice, 1).handle) && strstr(error(), "lines chosen out of order"));
    CHECK(!handle_is_valid(git::apply_lines(context, repository, unstaged, line_past, 1).handle) && strstr(error(), "past its hunk's"));
    CHECK(!handle_is_valid(git::apply_lines(context, repository, unstaged, context_chosen, 1).handle) && strstr(error(), "a context line is chosen"));
    CHECK(_git(root, quiet, PYCO_COUNT_OF(quiet)) == 0);
    git::close(&unstaged);

    // One '+' of a staged hunk unstaged: the other two stay staged, and the '-' stays undone.
    const char *add_all[] = {"add", "lines.txt"};
    CHECK(_git(root, add_all, PYCO_COUNT_OF(add_all)) == 0);
    git::hunks_t staged = {};
    CHECK(_hunks_of(context, repository, "lines.txt", git::side_t::staged, &staged) && staged.hunk_count == 2 && _hunk_line_is(staged.hunks[0], 3, "+TWO-b"));
    CHECK(_wrote(context, git::apply_lines(context, repository, staged, add_one, 1)));
    git::close(&staged);
    CHECK(_index_text(root, "lines.txt", text, sizeof(text)) && strstr(text, "line01|TWO-a|TWO-c|line03|") && !strstr(text, "TWO-b") && !strstr(text, "line02") && strstr(text, "|EIGHTEEN|"));
    CHECK(_git(root, reset, PYCO_COUNT_OF(reset)) == 0);

    // An untrusted handle: refused in words, the hunks still read.
    git::repository_t untrusted = git::open(context, root);
    CHECK(git::is_valid(context, untrusted));
    CHECK(_hunks_of(context, untrusted, "lines.txt", git::side_t::unstaged, &unstaged) && unstaged.hunk_count == 2);
    CHECK(!handle_is_valid(git::apply_lines(context, untrusted, unstaged, add_one, 1).handle) && strstr(error(), "not trusted"));
    CHECK(_git(root, quiet, PYCO_COUNT_OF(quiet)) == 0);
    git::close(&unstaged);
    git::close(context, untrusted);

    // A last line with no newline: "a\nb" made "a\nb\nc". Its hunk: " a", "-b", "\", "+b", "+c", "\".
    char end_path[PATH_MAX];
    _join(end_path, sizeof(end_path), root, "end.txt");
    CHECK(filesystem::write(end_path, "a\nb", 3) && _commit_all(root, "no newline at the end"));
    CHECK(filesystem::write(end_path, "a\nb\nc", 5));
    git::hunks_t ending = {};
    CHECK(_hunks_of(context, repository, "end.txt", git::side_t::unstaged, &ending) && ending.hunk_count == 1);
    if (ending.hunk_count == 1)
    {
        CHECK(_hunk_line_is(ending.hunks[0], 1, "-b") && _hunk_line_is(ending.hunks[0], 2, "\\ No newline at end of file") && _hunk_line_is(ending.hunks[0], 3, "+b") && _hunk_line_is(ending.hunks[0], 4, "+c"));
        // b's newline staged with b: the '-b' and '+b' chosen, '+c' left out with its own "\" line.
        uint32_t newline[] = {1, 3};
        git::line_choice_t with_its_line[] = {{0, newline, 2}};
        CHECK(_wrote(context, git::apply_lines(context, repository, ending, with_its_line, 1)));
        // "a\nb\n": its lines, and four bytes - b's newline staged (_git keeps an output's first line alone).
        char stored[64] = {};
        const char *size[] = {"cat-file", "-s", ":end.txt"};
        CHECK(_index_text(root, "end.txt", text, sizeof(text)) && strcmp(text, "a|b|") == 0); // each '\n' read as '|'
        CHECK(_git(root, size, PYCO_COUNT_OF(size), stored, sizeof(stored)) == 0 && strcmp(stored, "4") == 0);
        CHECK(_git(root, reset, PYCO_COUNT_OF(reset)) == 0);
        // '+c' alone: "b" would stay without its newline before "c" - refused; a "\" line chosen - refused.
        uint32_t c_alone[] = {4};
        uint32_t marker[] = {2};
        git::line_choice_t split[] = {{0, c_alone, 1}};
        git::line_choice_t marker_chosen[] = {{0, marker, 1}};
        CHECK(!handle_is_valid(git::apply_lines(context, repository, ending, split, 1).handle) && strstr(error(), "missing newline"));
        CHECK(!handle_is_valid(git::apply_lines(context, repository, ending, marker_chosen, 1).handle) && strstr(error(), "No newline at end of file"));
        CHECK(_git(root, quiet, PYCO_COUNT_OF(quiet)) == 0);
    }
    git::close(&ending);

    // A whole-only answer: a new file staged.
    char new_path[PATH_MAX];
    _join(new_path, sizeof(new_path), root, "new.txt");
    const char *add_new[] = {"add", "new.txt"};
    CHECK(filesystem::write(new_path, "new\n", 4) && _git(root, add_new, PYCO_COUNT_OF(add_new)) == 0);
    git::hunks_t whole = {};
    CHECK(_hunks_of(context, repository, "new.txt", git::side_t::staged, &whole) && whole.whole_only);
    uint32_t first_line[] = {0};
    git::line_choice_t new_line[] = {{0, first_line, 1}};
    CHECK(!handle_is_valid(git::apply_lines(context, repository, whole, new_line, 1).handle) && strstr(error(), "cannot be staged alone"));
    git::close(&whole);
    CHECK(_git(root, reset, PYCO_COUNT_OF(reset)) == 0);

    git::close(context, repository);
}

// The branch HEAD names, into `branch`: -> false when HEAD is detached.
static bool _head_branch(const char *root, char *branch, size_t capacity)
{
    const char *symbolic[] = {"symbolic-ref", "--short", "-q", "HEAD"};
    return _git(root, symbolic, PYCO_COUNT_OF(symbolic), branch, capacity) == 0;
}

static bool _head_is(const char *root, const char *expected)
{
    char branch[256];
    return _head_branch(root, branch, sizeof(branch)) && strcmp(branch, expected) == 0;
}

static bool _ref_there(const char *root, const char *name)
{
    const char *verify[] = {"rev-parse", "--verify", "--quiet", "--end-of-options", name};
    return _git(root, verify, PYCO_COUNT_OF(verify)) == 0;
}

static bool _stashes_of(git::context_t context, git::repository_t repository, git::stash_list_t *stashes)
{
    git::request_t asked = git::stash_list(context, repository);
    return handle_is_valid(asked.handle) && git::wait(context, asked, 30.0) && git::take(context, asked, stashes);
}

// A write refused in git's words: -> true when it failed and error() holds `words`.
static bool _refused_with(git::context_t context, git::request_t asked, const char *words)
{
    bool failed = handle_is_valid(asked.handle) && git::wait(context, asked, 60.0) && !git::take(context, asked);
    return failed && strstr(error(), words) != nullptr;
}

// **Branches made and switched to** (git slice 1), on a trusted handle: a branch made and HEAD left where it was;
// a name taken, one git cannot be, none and one past the bound refused; a switch, and "-" back; no branch made
// silently from a remote's of that name, and one made tracking it when asked; a dirty tree refused in git's words,
// HEAD kept; a detached switch; and every write refused on an untrusted handle.
static void test_branch_writes(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("branch-writes", root, sizeof(root)));
    git::repository_t repository = git::open(context, root, nullptr, nullptr, {.trusted = true});
    CHECK(git::is_valid(context, repository));

    // Made at HEAD, HEAD left on main; made again, refused.
    CHECK(_wrote(context, git::create_branch(context, repository, string("feature"))));
    CHECK(_ref_there(root, "refs/heads/feature") && _head_is(root, "main"));
    CHECK(_refused_with(context, git::create_branch(context, repository, string("feature")), "already exists"));
    // A name git cannot be is git's refusal - one beginning with '-' never read as an option.
    CHECK(_refused_with(context, git::create_branch(context, repository, string("-x")), "not a valid branch name"));
    CHECK(_refused_with(context, git::create_branch(context, repository, string("a..b")), "not a valid branch name"));
    CHECK(_refused_with(context, git::create_branch(context, repository, string("-x"), {}, git::BRANCH_SWITCH), "not a valid branch name") && _head_is(root, "main"));
    // None, and one past the bound: refused here, nothing started.
    char long_name[git::BRANCH_NAME_BYTES + 2];
    memset(long_name, 'b', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = 0;
    CHECK(!handle_is_valid(git::create_branch(context, repository, {}).handle) && strstr(error(), "no name"));
    CHECK(!handle_is_valid(git::create_branch(context, repository, string(long_name)).handle) && strstr(error(), "BRANCH_NAME_BYTES"));
    CHECK(!handle_is_valid(git::switch_to(context, repository, {}).handle) && strstr(error(), "no name"));

    // A switch, and "-" back: git's own previous branch.
    CHECK(_wrote(context, git::switch_to(context, repository, string("feature"))) && _head_is(root, "feature"));
    CHECK(_wrote(context, git::switch_to(context, repository, string("-"))) && _head_is(root, "main"));
    CHECK(git::unfinished(context) == 0);

    // No branch made silently from a remote's of that name; made tracking it when asked, and switched to.
    const char *remote[] = {"remote", "add", "origin", "/nonexistent-origin"};
    const char *remote_branch[] = {"update-ref", "refs/remotes/origin/guessed", "HEAD"};
    CHECK(_git(root, remote, PYCO_COUNT_OF(remote)) == 0 && _git(root, remote_branch, PYCO_COUNT_OF(remote_branch)) == 0);
    CHECK(_refused_with(context, git::switch_to(context, repository, string("guessed")), "guessed") && !_ref_there(root, "refs/heads/guessed") && _head_is(root, "main"));
    CHECK(_wrote(context, git::create_branch(context, repository, string("guessed"), string("origin/guessed"), git::BRANCH_TRACK | git::BRANCH_SWITCH)));
    char merge[256] = {};
    const char *merge_of[] = {"config", "branch.guessed.merge"};
    CHECK(_head_is(root, "guessed") && _git(root, merge_of, PYCO_COUNT_OF(merge_of), merge, sizeof(merge)) == 0 && strcmp(merge, "refs/heads/guessed") == 0);
    // Without BRANCH_TRACK, no upstream.
    CHECK(_wrote(context, git::create_branch(context, repository, string("untracked"), string("origin/guessed"))));
    const char *untracked_merge[] = {"config", "branch.untracked.merge"};
    CHECK(_ref_there(root, "refs/heads/untracked") && _git(root, untracked_merge, PYCO_COUNT_OF(untracked_merge)) == 1);
    CHECK(_wrote(context, git::switch_to(context, repository, string("main"))));

    // A dirty tree the switch would overwrite: refused in git's words, HEAD and the change kept.
    char file[PATH_MAX];
    _join(file, sizeof(file), root, "file.txt");
    CHECK(_wrote(context, git::switch_to(context, repository, string("feature"))));
    CHECK(filesystem::write_text(file, "feature's\n") && _commit_all(root, "feature's change"));
    CHECK(_wrote(context, git::switch_to(context, repository, string("main"))));
    CHECK(filesystem::write_text(file, "main's, not committed\n"));
    CHECK(_refused_with(context, git::switch_to(context, repository, string("feature")), "would be overwritten") && _head_is(root, "main"));
    const char *changed[] = {"diff", "--quiet"};
    CHECK(_git(root, changed, PYCO_COUNT_OF(changed)) == 1); // the change kept
    // **Its answer, a `switch_t`** (B3): the same refusal told apart as `local_changes` - from switch_to and from
    // create_branch's BRANCH_SWITCH alike - untracked files the target tracks as `untracked_overwritten`, and a name gone
    // as `failed`, git's words kept each time; nothing switched.
    git::switch_t switched = {};
    git::request_t switching = git::switch_to(context, repository, string("feature"));
    CHECK(handle_is_valid(switching.handle) && git::wait(context, switching, 60.0) && git::take(context, switching, &switched) && switched.refusal == git::switch_refusal_t::local_changes);
    CHECK(strstr(switched.words, "would be overwritten") && _head_is(root, "main"));
    switching = git::create_branch(context, repository, string("from-feature"), string("feature"), git::BRANCH_SWITCH);
    CHECK(handle_is_valid(switching.handle) && git::wait(context, switching, 60.0) && git::take(context, switching, &switched) && switched.refusal == git::switch_refusal_t::local_changes && _head_is(root, "main"));
    const char *restore[] = {"checkout", "--", "file.txt"};
    CHECK(_git(root, restore, PYCO_COUNT_OF(restore)) == 0);
    char tracked_there[PATH_MAX];
    _join(tracked_there, sizeof(tracked_there), root, "only-on-feature.txt");
    CHECK(_wrote(context, git::switch_to(context, repository, string("feature"))) && filesystem::write_text(tracked_there, "feature's\n") && _commit_all(root, "a file of feature's own"));
    CHECK(_wrote(context, git::switch_to(context, repository, string("main"))) && filesystem::write_text(tracked_there, "an untracked one, here\n"));
    switching = git::switch_to(context, repository, string("feature"));
    CHECK(handle_is_valid(switching.handle) && git::wait(context, switching, 60.0) && git::take(context, switching, &switched) && switched.refusal == git::switch_refusal_t::untracked_overwritten && _head_is(root, "main"));
    filesystem::remove(tracked_there);
    switching = git::switch_to(context, repository, string("no-such-branch"));
    CHECK(handle_is_valid(switching.handle) && git::wait(context, switching, 60.0) && git::take(context, switching, &switched) && switched.refusal == git::switch_refusal_t::failed && switched.words[0]);
    switching = git::switch_to(context, repository, string("feature"));
    CHECK(handle_is_valid(switching.handle) && git::wait(context, switching, 60.0) && git::take(context, switching, &switched) && switched.refusal == git::switch_refusal_t::none && _head_is(root, "feature"));
    CHECK(_wrote(context, git::switch_to(context, repository, string("main"))));

    // Detached at a commit-ish.
    char branch[256];
    CHECK(_wrote(context, git::switch_to(context, repository, string("feature~1"), git::SWITCH_DETACH)) && !_head_branch(root, branch, sizeof(branch)));
    CHECK(_wrote(context, git::switch_to(context, repository, string("main"))) && _head_is(root, "main"));
    git::close(context, repository);

    // Untrusted: every write refused before git starts.
    git::repository_t untrusted = git::open(context, root);
    CHECK(!handle_is_valid(git::switch_to(context, untrusted, string("feature")).handle) && strstr(error(), "not trusted"));
    CHECK(!handle_is_valid(git::create_branch(context, untrusted, string("other")).handle) && strstr(error(), "not trusted"));
    CHECK(_head_is(root, "main") && !_ref_there(root, "refs/heads/other"));
    git::close(context, untrusted);
}

// **The stash** (git slice 1): a change put away with a message beginning with '-', listed; an untracked file put
// away under STASH_UNTRACKED and popped back; applied and kept; a conflict failing in git's words with the entry kept;
// nothing to save no failure; an entry that is not refused in words; untrusted, the writes refused and the list read.
static void test_stash_writes(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("stash-writes", root, sizeof(root)));
    git::repository_t repository = git::open(context, root, nullptr, nullptr, {.trusted = true});
    CHECK(git::is_valid(context, repository));
    char file[PATH_MAX];
    char added[PATH_MAX];
    _join(file, sizeof(file), root, "file.txt");
    _join(added, sizeof(added), root, "added.txt");
    const char *quiet[] = {"diff", "--quiet", "HEAD"};
    git::stash_list_t stashes = {};

    // None yet: an empty answer.
    CHECK(_stashes_of(context, repository, &stashes) && stashes.entry_count == 0);
    git::close(&stashes);

    // A change put away, its message one argument whatever it begins with.
    CHECK(filesystem::write_text(file, "changed\n"));
    CHECK(_wrote(context, git::stash_push(context, repository, string("-first"))));
    CHECK(_git(root, quiet, PYCO_COUNT_OF(quiet)) == 0);
    CHECK(_stashes_of(context, repository, &stashes) && stashes.entry_count == 1);
    if (stashes.entry_count == 1)
    {
        CHECK(stashes.entries[0].index == 0 && stashes.entries[0].time == 978307200 && strstr(stashes.entries[0].subject.data, "-first")); // the suite's GIT_COMMITTER_DATE, 2001-01-01
    }
    git::close(&stashes);

    // An untracked file: left alone without STASH_UNTRACKED (nothing tracked changed: nothing to save, no failure),
    // put away with it.
    CHECK(filesystem::write_text(added, "added\n"));
    CHECK(_wrote(context, git::stash_push(context, repository)));
    CHECK(filesystem::exists(added) && _stashes_of(context, repository, &stashes) && stashes.entry_count == 1);
    git::close(&stashes);
    CHECK(_wrote(context, git::stash_push(context, repository, string("untracked"), git::STASH_UNTRACKED)));
    CHECK(!filesystem::exists(added) && _stashes_of(context, repository, &stashes) && stashes.entry_count == 2);
    if (stashes.entry_count == 2)
    {
        CHECK(strstr(stashes.entries[0].subject.data, "untracked") && strstr(stashes.entries[1].subject.data, "-first")); // newest first
    }
    git::close(&stashes);

    // Popped: the file back, the entry gone. Applied: the change back, the entry kept.
    CHECK(_wrote(context, git::stash_apply(context, repository, 0, git::STASH_POP)));
    CHECK(filesystem::exists(added) && _stashes_of(context, repository, &stashes) && stashes.entry_count == 1);
    git::close(&stashes);
    filesystem::remove(added);
    CHECK(_wrote(context, git::stash_apply(context, repository, 0)));
    CHECK(_git(root, quiet, PYCO_COUNT_OF(quiet)) == 1 && _stashes_of(context, repository, &stashes) && stashes.entry_count == 1);
    git::close(&stashes);

    // A conflict: git's failure in its words, the entry kept.
    const char *hard[] = {"reset", "-q", "--hard"};
    CHECK(_git(root, hard, PYCO_COUNT_OF(hard)) == 0 && filesystem::write_text(file, "conflicting\n") && _commit_all(root, "conflicting"));
    git::request_t conflicted = git::stash_apply(context, repository, 0, git::STASH_POP);
    CHECK(handle_is_valid(conflicted.handle) && git::wait(context, conflicted, 60.0) && !git::take(context, conflicted) && strlen(error()) > 0);
    CHECK(_stashes_of(context, repository, &stashes) && stashes.entry_count == 1);
    git::close(&stashes);
    CHECK(_git(root, hard, PYCO_COUNT_OF(hard)) == 0);

    // Nothing to save: no failure, and nothing made.
    CHECK(_wrote(context, git::stash_push(context, repository)) && _stashes_of(context, repository, &stashes) && stashes.entry_count == 1);
    git::close(&stashes);

    // **The answers** (B3). A push says whether it made a stash and its commit: nothing to save is `made` false, a change
    // put away is the stash list's newest entry, by name.
    git::stash_made_t made = {};
    git::request_t pushed = git::stash_push(context, repository);
    CHECK(handle_is_valid(pushed.handle) && git::wait(context, pushed, 60.0) && git::take(context, pushed, &made) && !made.made && !made.object_name[0]);
    CHECK(filesystem::write_text(file, "made\n"));
    pushed = git::stash_push(context, repository, string("named"));
    CHECK(handle_is_valid(pushed.handle) && git::wait(context, pushed, 60.0) && git::take(context, pushed, &made) && made.made && strlen(made.object_name) == 40);
    CHECK(_stashes_of(context, repository, &stashes) && stashes.entry_count == 2 && _text_is(stashes.entries[0].object_name, made.object_name));
    char older[64] = {};
    if (stashes.entry_count == 2)
    {
        snprintf(older, sizeof(older), "%.*s", (int)stashes.entries[1].object_name.length, stashes.entries[1].object_name.data);
    }
    git::close(&stashes);
    // An apply with `expected`: the entry it names applied; another's name at that index is `changed`, nothing run.
    git::stash_apply_t applied = {};
    git::request_t applying = git::stash_apply(context, repository, 0, 0, string(older));
    CHECK(handle_is_valid(applying.handle) && git::wait(context, applying, 60.0) && git::take(context, applying, &applied) && applied.refusal == git::stash_apply_refusal_t::changed && applied.kept);
    CHECK(_git(root, quiet, PYCO_COUNT_OF(quiet)) == 0); // nothing applied
    applying = git::stash_apply(context, repository, 0, git::STASH_POP, string(made.object_name));
    CHECK(handle_is_valid(applying.handle) && git::wait(context, applying, 60.0) && git::take(context, applying, &applied) && applied.refusal == git::stash_apply_refusal_t::none && !applied.kept);
    CHECK(_git(root, quiet, PYCO_COUNT_OF(quiet)) == 1 && _stashes_of(context, repository, &stashes) && stashes.entry_count == 1);
    git::close(&stashes);
    CHECK(!handle_is_valid(git::stash_apply(context, repository, 0, 0, string("not-a-name")).handle) && strstr(error(), "not an object name"));
    // A conflict told apart from a failure: the pop conflicting is `conflicted` and kept; an entry that is not is `failed`.
    CHECK(_git(root, hard, PYCO_COUNT_OF(hard)) == 0 && filesystem::write_text(file, "conflicting again\n") && _commit_all(root, "conflicting again"));
    applying = git::stash_apply(context, repository, 0, git::STASH_POP);
    CHECK(handle_is_valid(applying.handle) && git::wait(context, applying, 60.0) && git::take(context, applying, &applied) && applied.refusal == git::stash_apply_refusal_t::conflicted && applied.kept);
    CHECK(_git(root, hard, PYCO_COUNT_OF(hard)) == 0);
    applying = git::stash_apply(context, repository, 99);
    CHECK(handle_is_valid(applying.handle) && git::wait(context, applying, 60.0) && git::take(context, applying, &applied) && applied.refusal == git::stash_apply_refusal_t::failed && applied.words[0]);
    applying = git::stash_apply(context, repository, 99, 0, string(older)); // no entry there: not the one expected
    CHECK(handle_is_valid(applying.handle) && git::wait(context, applying, 60.0) && git::take(context, applying, &applied) && applied.refusal == git::stash_apply_refusal_t::changed && !applied.kept);
    // An entry that is not: git's words.
    git::request_t missing = git::stash_apply(context, repository, 99);
    CHECK(handle_is_valid(missing.handle) && git::wait(context, missing, 60.0) && !git::take(context, missing) && strstr(error(), "only has 1 entr"));
    CHECK(git::unfinished(context) == 0);
    git::close(context, repository);

    // Untrusted: the writes refused, the list read.
    git::repository_t untrusted = git::open(context, root);
    CHECK(!handle_is_valid(git::stash_push(context, untrusted).handle) && strstr(error(), "not trusted"));
    CHECK(!handle_is_valid(git::stash_apply(context, untrusted, 0).handle) && strstr(error(), "not trusted"));
    CHECK(_stashes_of(context, untrusted, &stashes) && stashes.entry_count == 1);
    git::close(&stashes);
    git::close(context, untrusted);
}

// **A whole write is never killed half-way** (git slice 1): a switch whose post-checkout hook sleeps a second and then
// leaves a mark, let go three ways while the hook sleeps - cancelled (counted by `unfinished` until it ends), the
// context destroyed, its repository closed - and each time the switch finished: HEAD on the branch, the mark left, no
// index.lock - and a commit cancelled while its pre-commit hook sleeps, done after with no lock left.
// **Fetch, pull and push** (slice 2), against a bare repository in the suite's scratch - a plain path remote, git's
// local transport: nothing leaves the machine. Two clones of it, A (the library's, trusted) and B (the fixtures' git).
static bool _synced(git::context_t context, git::request_t asked, git::sync_t *sync)
{
    return handle_is_valid(asked.handle) && git::wait(context, asked, 60.0) && git::take(context, asked, sync);
}

static bool _rev_of(const char *root, const char *spec, char *name, size_t capacity)
{
    const char *parse[] = {"rev-parse", "--verify", "--quiet", spec};
    return _git(root, parse, PYCO_COUNT_OF(parse), name, capacity) == 0 && name[0];
}

static bool _commit_file(const char *root, const char *file_name, const char *text, const char *message)
{
    char file[PATH_MAX];
    _join(file, sizeof(file), root, file_name);
    const char *add[] = {"add", file_name};
    const char *commit[] = {"commit", "-q", "-m", message};
    return filesystem::write_text(file, text) && _git(root, add, PYCO_COUNT_OF(add)) == 0 && _git(root, commit, PYCO_COUNT_OF(commit)) == 0;
}

// A fetch's locks in a git directory: packed-refs' and the remote-tracking main's - what a fetch killed in its ref
// update would leave.
static bool _locks_under(const char *directory)
{
    char packed[PATH_MAX];
    _join(packed, sizeof(packed), directory, "packed-refs.lock");
    char head[PATH_MAX];
    _join(head, sizeof(head), directory, "refs/remotes/origin/main.lock");
    return filesystem::exists(packed) || filesystem::exists(head);
}

static void test_sync(git::context_t context)
{
    char seed[PATH_MAX];
    CHECK(_repository("sync-seed", seed, sizeof(seed)));
    char origin[PATH_MAX];
    char a[PATH_MAX];
    char b[PATH_MAX];
    _join(origin, sizeof(origin), g_scratch, "sync-origin.git");
    _join(a, sizeof(a), g_scratch, "sync-a");
    _join(b, sizeof(b), g_scratch, "sync-b");
    const char *bare[] = {"clone", "-q", "--bare", seed, origin};
    const char *clone_a[] = {"clone", "-q", origin, a};
    const char *clone_b[] = {"clone", "-q", origin, b};
    CHECK(_git(g_scratch, bare, PYCO_COUNT_OF(bare)) == 0 && _git(g_scratch, clone_a, PYCO_COUNT_OF(clone_a)) == 0 && _git(g_scratch, clone_b, PYCO_COUNT_OF(clone_b)) == 0);
    git::repository_t repository = git::open(context, a, nullptr, nullptr, {.trusted = true});
    CHECK(git::is_valid(context, repository));
    git::sync_t sync = {};
    char before[128];
    char after[128];
    char name[128];
    const char *push_b[] = {"push", "-q", "origin", "main"};

    // 1. fetch, nothing new: no change, level with its upstream.
    CHECK(_synced(context, git::fetch(context, repository), &sync) && sync.refusal == git::sync_refusal_t::none && sync.change_count == 0);
    CHECK(_text_is(sync.branch, "refs/heads/main") && _text_is(sync.upstream, "refs/remotes/origin/main") && sync.tracked && sync.ahead == 0 && sync.behind == 0);
    git::close(&sync);
    // ... B's commit pushed by its own git: A's fetch says origin/main moved, and A is behind by one.
    CHECK(_commit_file(b, "b.txt", "from b\n", "from b") && _git(b, push_b, PYCO_COUNT_OF(push_b)) == 0);
    CHECK(_synced(context, git::fetch(context, repository, string("origin")), &sync) && sync.refusal == git::sync_refusal_t::none && sync.change_count == 1);
    CHECK(sync.change_count == 1 && _text_is(sync.changes[0].name, "refs/remotes/origin/main") && sync.changes[0].change == git::ref_change_t::moved && sync.changes[0].old_name.length && sync.changes[0].new_name.length);
    CHECK(sync.behind == 1 && sync.ahead == 0);
    git::close(&sync);
    // ... a remote that is not one of A's own, by name, a path or a URL: refused in words before anything reaches it.
    CHECK(_synced(context, git::fetch(context, repository, string("nope")), &sync) && sync.refusal == git::sync_refusal_t::failed && strstr(sync.words.data, "no remote named"));
    git::close(&sync);
    CHECK(_synced(context, git::fetch(context, repository, string(origin)), &sync) && sync.refusal == git::sync_refusal_t::failed && strstr(sync.words.data, "no remote named"));
    git::close(&sync);
    CHECK(!handle_is_valid(git::fetch(context, repository, string_t{"or\0igin", 7}).handle)); // a zero byte: refused at the door

    // 2. pull, fast-forward: A's HEAD is origin/main's - its merge said as `merging` (the library's stage, never git's
    //    words) while A's post-merge hook sleeps, the network part's last line still held beside it.
    char merge_hook[PATH_MAX];
    char merging_mark[PATH_MAX];
    char hook_text[2 * PATH_MAX];
    _join(merge_hook, sizeof(merge_hook), a, ".git/hooks");
    filesystem::make_directory(merge_hook);
    _join(merge_hook, sizeof(merge_hook), a, ".git/hooks/post-merge");
    _join(merging_mark, sizeof(merging_mark), g_scratch, "sync-merging-mark");
    snprintf(hook_text, sizeof(hook_text), "#!/bin/sh\necho merging > '%s'\nsleep 2\n", merging_mark);
    _script(merge_hook, hook_text);
    git::request_t pulling = git::pull(context, repository);
    git::sync_progress_t seen = {};
    float64_t merge_limit = now() + 30.0;
    while (handle_is_valid(pulling.handle) && now() < merge_limit && !filesystem::exists(merging_mark))
    {
        git::progress(context, pulling, &seen); // reads on, as a frame's ask would
        thread_sleep(20);
    }
    git::progress(context, pulling, &seen);
    CHECK(filesystem::exists(merging_mark) && seen.stage == git::sync_stage_t::merging);
    CHECK(git::wait(context, pulling, 60.0) && git::take(context, pulling, &sync) && sync.refusal == git::sync_refusal_t::none && sync.behind == 0 && sync.ahead == 0);
    git::close(&sync);
    filesystem::remove(merge_hook);
    filesystem::remove(merging_mark);
    CHECK(_rev_of(a, "HEAD", before, sizeof(before)) && _rev_of(a, "origin/main", after, sizeof(after)) && strcmp(before, after) == 0);
    // ... diverged: a commit on each side - refused, ahead 1 and behind 1, nothing merged.
    CHECK(_commit_file(a, "a.txt", "from a\n", "from a") && _commit_file(b, "b2.txt", "from b again\n", "from b again") && _git(b, push_b, PYCO_COUNT_OF(push_b)) == 0);
    CHECK(_rev_of(a, "HEAD", before, sizeof(before)));
    CHECK(_synced(context, git::pull(context, repository), &sync) && sync.refusal == git::sync_refusal_t::diverged && sync.ahead == 1 && sync.behind == 1);
    git::close(&sync);
    CHECK(_rev_of(a, "HEAD", after, sizeof(after)) && strcmp(before, after) == 0);

    // 3. push, with the remote ahead: rejected, the remote's main as B left it.
    CHECK(_rev_of(origin, "main", before, sizeof(before)));
    CHECK(_synced(context, git::push(context, repository), &sync) && sync.refusal == git::sync_refusal_t::rejected && sync.words.length);
    git::close(&sync);
    CHECK(_rev_of(origin, "main", after, sizeof(after)) && strcmp(before, after) == 0);
    // ... level with origin again (the fixtures' own reset), then a commit pushed: one change, the remote's main moved.
    const char *reset[] = {"reset", "-q", "--hard", "origin/main"};
    CHECK(_git(a, reset, PYCO_COUNT_OF(reset)) == 0 && _commit_file(a, "a2.txt", "from a again\n", "from a again"));
    CHECK(_synced(context, git::push(context, repository), &sync) && sync.refusal == git::sync_refusal_t::none && sync.change_count == 1 && _text_is(sync.changes[0].name, "refs/heads/main"));
    CHECK(sync.ahead == 0 && sync.behind == 0); // origin/main moved with it
    git::close(&sync);
    CHECK(_rev_of(origin, "main", after, sizeof(after)) && _rev_of(a, "HEAD", name, sizeof(name)) && strcmp(after, name) == 0);
    // ... the remote's own refusal: a pre-receive hook in the bare repository, its line among the words.
    char hook[PATH_MAX];
    char hooks[PATH_MAX];
    _join(hooks, sizeof(hooks), origin, "hooks");
    filesystem::make_directory(hooks);
    _join(hook, sizeof(hook), hooks, "pre-receive");
    _script(hook, "#!/bin/sh\necho 'denied by the test hook'\nexit 1\n");
    CHECK(_commit_file(a, "a3.txt", "refused\n", "refused"));
    CHECK(_synced(context, git::push(context, repository), &sync) && sync.refusal == git::sync_refusal_t::remote_rejected && strstr(sync.words.data, "declined") && strstr(sync.words.data, "denied by the test hook"));
    git::close(&sync);
    filesystem::remove(hook);
    // ... a branch with no upstream: refused, pull and push alike - then published, its upstream set.
    const char *lonely[] = {"switch", "-q", "-c", "lonely"};
    CHECK(_git(a, lonely, PYCO_COUNT_OF(lonely)) == 0);
    CHECK(_synced(context, git::pull(context, repository), &sync) && sync.refusal == git::sync_refusal_t::no_upstream && _text_is(sync.branch, "refs/heads/lonely"));
    git::close(&sync);
    CHECK(_synced(context, git::push(context, repository), &sync) && sync.refusal == git::sync_refusal_t::no_upstream);
    git::close(&sync);
    CHECK(_synced(context, git::push(context, repository, {}, git::PUSH_PUBLISH), &sync) && sync.refusal == git::sync_refusal_t::none && sync.change_count == 1 && sync.changes[0].change == git::ref_change_t::added);
    CHECK(_text_is(sync.upstream, "refs/remotes/origin/lonely") && sync.tracked);
    git::close(&sync);
    CHECK(_rev_of(origin, "lonely", name, sizeof(name)));
    // ... a branch whose full name passes the refspec's room (each component within git's own limits), with an upstream
    //     of the same name: push is refused in words, before anything starts, and the remote's ref has not moved.
    char long_branch[512];
    size_t long_length = (size_t)snprintf(long_branch, sizeof(long_branch), "long");
    for (uint32_t component = 0; component < 6; component++)
    {
        long_length += (size_t)snprintf(long_branch + long_length, sizeof(long_branch) - long_length, "/%u-%s", component, "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwx");
    }
    CHECK(2 * (strlen("refs/heads/") + long_length) + 1 > 2 * git::BRANCH_NAME_BYTES + 63);
    const char *long_switch[] = {"switch", "-q", "-c", long_branch};
    const char *long_publish[] = {"push", "-q", "-u", "origin", long_branch};
    CHECK(_git(a, long_switch, PYCO_COUNT_OF(long_switch)) == 0 && _git(a, long_publish, PYCO_COUNT_OF(long_publish)) == 0);
    CHECK(_rev_of(origin, long_branch, before, sizeof(before)));
    CHECK(_commit_file(a, "long.txt", "past the room\n", "past the room"));
    CHECK(_synced(context, git::push(context, repository), &sync) && sync.refusal == git::sync_refusal_t::failed && strstr(sync.words.data, "cut name"));
    git::close(&sync);
    CHECK(_rev_of(origin, long_branch, after, sizeof(after)) && strcmp(before, after) == 0);
    // ... detached: no branch to move.
    const char *detach[] = {"switch", "-q", "--detach"};
    CHECK(_git(a, detach, PYCO_COUNT_OF(detach)) == 0);
    CHECK(_synced(context, git::pull(context, repository), &sync) && sync.refusal == git::sync_refusal_t::detached && !sync.branch.length);
    git::close(&sync);
    const char *back[] = {"switch", "-q", "main"};
    CHECK(_git(a, back, PYCO_COUNT_OF(back)) == 0);

    // 4. A fetch cancelled in its network part: A's own config names an upload-pack that sleeps first. Stopped (SIGTERM
    //    to its group), it never reaches its end; no lock is left, and the next fetch works.
    char slow[PATH_MAX];
    char started[PATH_MAX];
    char mark[PATH_MAX];
    _join(slow, sizeof(slow), g_scratch, "sync-slow-upload-pack");
    _join(started, sizeof(started), g_scratch, "sync-slow-started");
    _join(mark, sizeof(mark), g_scratch, "sync-slow-mark");
    char text[4 * PATH_MAX];
    snprintf(text, sizeof(text), "#!/bin/sh\necho started > '%s'\nsleep 3\necho reached > '%s'\nexec git-upload-pack \"$@\"\n", started, mark);
    _script(slow, text);
    char slow_quoted[PATH_MAX + 2];
    snprintf(slow_quoted, sizeof(slow_quoted), "'%s'", slow); // git runs it through the shell, and the scratch's path has a space ("Application Support")
    const char *slow_on[] = {"config", "remote.origin.uploadpack", slow_quoted};
    const char *slow_off[] = {"config", "--unset", "remote.origin.uploadpack"};
    CHECK(_git(a, slow_on, PYCO_COUNT_OF(slow_on)) == 0);
    git::request_t asked = git::fetch(context, repository);
    CHECK(handle_is_valid(asked.handle));
    float64_t until = now() + 10.0;
    git::sync_progress_t progress = {};
    while (now() < until && !filesystem::exists(started)) // its network part reached: the upload-pack has started
    {
        git::progress(context, asked, &progress); // reads on, as a frame's ask would
        thread_sleep(20);
    }
    CHECK(filesystem::exists(started) && !git::done(context, asked));
    git::progress(context, asked, &progress);
    CHECK(progress.stage == git::sync_stage_t::network); // the upload-pack started: the network part
    git::cancel(context, asked);
    thread_sleep(4000); // past the sleep the stopped upload-pack would have ended
    CHECK(!filesystem::exists(mark));
    char git_directory[PATH_MAX];
    _join(git_directory, sizeof(git_directory), a, ".git");
    CHECK(!_locks_under(git_directory));
    CHECK(_git(a, slow_off, PYCO_COUNT_OF(slow_off)) == 0);
    CHECK(_synced(context, git::fetch(context, repository), &sync) && sync.refusal == git::sync_refusal_t::none);
    git::close(&sync);
    CHECK(!git::progress(context, git::request_t{}, &progress)); // no sync: nothing to say

    // 5. Untrusted: fetch, pull and push refused before anything starts - the upload-pack the config names never runs.
    //    First shown able to run: a trusted fetch leaves its mark.
    snprintf(text, sizeof(text), "#!/bin/sh\necho ran > '%s'\nexec git-upload-pack \"$@\"\n", mark);
    _script(slow, text);
    CHECK(_git(a, slow_on, PYCO_COUNT_OF(slow_on)) == 0);
    CHECK(_synced(context, git::fetch(context, repository), &sync) && sync.refusal == git::sync_refusal_t::none && filesystem::exists(mark));
    git::close(&sync);
    filesystem::remove(mark);
    git::close(context, repository);
    git::repository_t untrusted = git::open(context, a);
    CHECK(git::is_valid(context, untrusted));
    CHECK(!handle_is_valid(git::fetch(context, untrusted).handle) && strstr(error(), "not trusted"));
    CHECK(!handle_is_valid(git::pull(context, untrusted).handle) && !handle_is_valid(git::push(context, untrusted).handle));
    thread_sleep(200);
    CHECK(!filesystem::exists(mark));
    git::close(context, untrusted);
}

// **The operation in progress, and its abort, continue and skip**: the state read with status from the git
// directory's files, then the three doors - a merge continued with no editor and its message git's, aborted; a rebase's
// steps, skipped into its next stop and continued; a cherry-pick's empty resolution and its skip; a revert aborted; and
// the guards: another operation named, a merge's skip, an untrusted handle, and files not of their form - a FIFO, a
// name that is no object, a control byte in a head-name, a count that is no number.
static bool _operation_of(git::context_t context, git::repository_t repository, git::operation_state_t *state)
{
    git::status_t status = {};
    git::request_t asked = git::status(context, repository);
    bool answered = handle_is_valid(asked.handle) && git::wait(context, asked, 30.0) && git::take(context, asked, &status);
    *state = status.operation;
    git::close(&status);
    return answered;
}

static bool _operated(git::context_t context, git::request_t asked, git::operation_answer_t *answer)
{
    *answer = {};
    return handle_is_valid(asked.handle) && git::wait(context, asked, 60.0) && git::take(context, asked, answer);
}

// main and `branch`, each from the first commit, changing file.txt's one line: a conflict whichever way they meet.
static bool _conflicting(const char *root, const char *branch)
{
    const char *create[] = {"switch", "-q", "-c", branch};
    const char *back[] = {"switch", "-q", "main"};
    return _git(root, create, PYCO_COUNT_OF(create)) == 0 && _commit_file(root, "file.txt", "theirs\n", branch) && _git(root, back, PYCO_COUNT_OF(back)) == 0 &&
           _commit_file(root, "file.txt", "ours\n", "ours");
}

// `revision`'s subject is `expected` (one ask, one line: `_git` keeps the first).
static bool _subject_is(const char *root, const char *revision, const char *expected)
{
    const char *subject[] = {"log", "-1", "--format=%s", revision};
    char said[256] = {};
    return _git(root, subject, PYCO_COUNT_OF(subject), said, sizeof(said)) == 0 && strcmp(said, expected) == 0;
}

static bool _file_is(const char *root, const char *name, const char *expected)
{
    char path[PATH_MAX];
    _join(path, sizeof(path), root, name);
    size_t length = 0;
    char *text = filesystem::read_text(g_allocator, path, &length);
    bool same = text && length == strlen(expected) && memcmp(text, expected, length) == 0;
    if (text)
    {
        free(g_allocator, text, length + 1);
    }
    return same;
}

static void test_operation(git::context_t context)
{
    using git::operation_refusal_t;
    using git::operation_t;
    git::operation_state_t state = {};
    git::operation_answer_t answer = {};
    char merge_other[128]; // the merge's other branch's commit, asked again in section 5
    char other[128];
    char name[128];
    char head[128];
    // **The editor variables cleared for the case, and put back after**: a shell may export GIT_EDITOR=true
    // (some tools' do), which every git the suite starts inherits - so with it set, the fixtures' continue never starts
    // core.editor, and the library's starting none would prove nothing.
    const char *const editor_variables[] = {"GIT_EDITOR", "VISUAL", "EDITOR"};
    char *kept_editors[PYCO_COUNT_OF(editor_variables)] = {};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(editor_variables); index++)
    {
        const char *value = getenv(editor_variables[index]);
        kept_editors[index] = value ? string_duplicate(g_allocator, value) : nullptr;
        unsetenv(editor_variables[index]);
    }

    // 1. A merge: read with its incoming commit; continue refused while unmerged; then continued with no editor.
    char merged[PATH_MAX];
    CHECK(_repository("operation-merge", merged, sizeof(merged)) && _conflicting(merged, "other") && _rev_of(merged, "other", merge_other, sizeof(merge_other)));
    char editor[PATH_MAX];
    char mark[PATH_MAX];
    _join(editor, sizeof(editor), g_scratch, "operation-editor");
    _join(mark, sizeof(mark), g_scratch, "operation-editor-mark");
    char text[2 * PATH_MAX];
    snprintf(text, sizeof(text), "#!/bin/sh\necho ran > '%s'\n", mark);
    _script(editor, text);
    char editor_quoted[PATH_MAX + 2];
    snprintf(editor_quoted, sizeof(editor_quoted), "'%s'", editor); // run by the shell, and the scratch's path has a space
    const char *set_editor[] = {"config", "core.editor", editor_quoted};
    const char *merge[] = {"merge", "-q", "other"};
    const char *add[] = {"add", "file.txt"};
    const char *continued[] = {"merge", "--continue"};
    const char *back_one[] = {"reset", "-q", "--hard", "HEAD~1"};
    CHECK(_git(merged, set_editor, PYCO_COUNT_OF(set_editor)) == 0);
    // ... the editor first shown starting: the fixtures' own git continues a merge through it, and it leaves its mark.
    CHECK(_git(merged, merge, PYCO_COUNT_OF(merge)) != 0 && _git(merged, add, PYCO_COUNT_OF(add)) == 0 && _git(merged, continued, PYCO_COUNT_OF(continued)) == 0);
    CHECK(filesystem::exists(mark));
    filesystem::remove(mark);
    CHECK(_git(merged, back_one, PYCO_COUNT_OF(back_one)) == 0 && _git(merged, merge, PYCO_COUNT_OF(merge)) != 0);
    git::repository_t repository = git::open(context, merged, nullptr, nullptr, {.trusted = true});
    CHECK(git::is_valid(context, repository));
    CHECK(_operation_of(context, repository, &state) && state.operation == operation_t::merge && strcmp(state.incoming, merge_other) == 0 && !state.in_merge);
    CHECK(_operated(context, git::operation_continue(context, repository, operation_t::merge), &answer) && answer.refusal == operation_refusal_t::unmerged);
    CHECK(answer.after.operation == operation_t::merge && _operation_of(context, repository, &state) && state.operation == operation_t::merge);
    _join(text, sizeof(text), merged, "file.txt");
    CHECK(filesystem::write_text(text, "resolved\n") && _git(merged, add, PYCO_COUNT_OF(add)) == 0);
    CHECK(_operated(context, git::operation_continue(context, repository, operation_t::merge), &answer) && answer.refusal == operation_refusal_t::none && answer.after.operation == operation_t::none);
    CHECK(_rev_of(merged, "HEAD^2", name, sizeof(name)) && strcmp(name, merge_other) == 0 && !filesystem::exists(mark)); // two parents, and no editor started
    // git's prepared message, its "# Conflicts:" list stripped: the subject alone, and no body. (`_git` keeps one line.)
    const char *subject[] = {"log", "-1", "--format=%s"};
    const char *body[] = {"log", "-1", "--format=%b"};
    char message[256] = {};
    CHECK(_git(merged, subject, PYCO_COUNT_OF(subject), message, sizeof(message)) == 0 && strcmp(message, "Merge branch 'other'") == 0);
    CHECK(_git(merged, body, PYCO_COUNT_OF(body), message, sizeof(message)) == 0 && message[0] == 0);

    // 2. A merge aborted: nothing in progress after, main's file and commit as they were.
    CHECK(_git(merged, back_one, PYCO_COUNT_OF(back_one)) == 0 && _rev_of(merged, "HEAD", head, sizeof(head)) && _git(merged, merge, PYCO_COUNT_OF(merge)) != 0);
    CHECK(_operated(context, git::operation_abort(context, repository, operation_t::merge), &answer) && answer.refusal == operation_refusal_t::none && answer.after.operation == operation_t::none);
    CHECK(_file_is(merged, "file.txt", "ours\n") && _rev_of(merged, "HEAD", name, sizeof(name)) && strcmp(name, head) == 0);

    // 3. A rebase of three commits onto a main that conflicts with the first and the third: its steps, its branch, onto.
    char rebased[PATH_MAX];
    CHECK(_repository("operation-rebase", rebased, sizeof(rebased)));
    const char *topic[] = {"switch", "-q", "-c", "topic"};
    const char *to_main[] = {"switch", "-q", "main"};
    const char *to_topic[] = {"switch", "-q", "topic"};
    CHECK(_git(rebased, topic, PYCO_COUNT_OF(topic)) == 0 && _commit_file(rebased, "file.txt", "t1\n", "t1") && _commit_file(rebased, "other.txt", "x\n", "t2") &&
          _commit_file(rebased, "file.txt", "t3\n", "t3"));
    CHECK(_git(rebased, to_main, PYCO_COUNT_OF(to_main)) == 0 && _commit_file(rebased, "file.txt", "main\n", "m") && _rev_of(rebased, "main", head, sizeof(head)));
    const char *rebase[] = {"rebase", "-q", "main"};
    CHECK(_git(rebased, to_topic, PYCO_COUNT_OF(to_topic)) == 0 && _git(rebased, rebase, PYCO_COUNT_OF(rebase)) != 0);
    git::repository_t second = git::open(context, rebased, nullptr, nullptr, {.trusted = true});
    CHECK(_operation_of(context, second, &state) && state.operation == operation_t::rebase && state.step == 1 && state.steps == 3);
    CHECK(strcmp(state.head_name, "refs/heads/topic") == 0 && strcmp(state.onto, head) == 0 && state.incoming[0]);
    // ... skipped: t2 applies, t3 stops on its own conflict - gone on and stopped, at step 3.
    CHECK(_operated(context, git::operation_skip(context, second, operation_t::rebase), &answer) && answer.refusal == operation_refusal_t::stopped);
    CHECK(answer.after.operation == operation_t::rebase && answer.after.step == 3 && answer.words[0]);
    // ... resolved and continued: done.
    _join(text, sizeof(text), rebased, "file.txt");
    CHECK(filesystem::write_text(text, "t3 resolved\n") && _git(rebased, add, PYCO_COUNT_OF(add)) == 0);
    CHECK(_operated(context, git::operation_continue(context, second, operation_t::rebase), &answer) && answer.refusal == operation_refusal_t::none && answer.after.operation == operation_t::none);
    CHECK(_subject_is(rebased, "HEAD", "t3") && _subject_is(rebased, "HEAD~1", "t2") && _subject_is(rebased, "HEAD~2", "m") && _subject_is(rebased, "HEAD~3", "first"));
    // ... a finished rebase's REBASE_HEAD stays behind, and is no rebase.
    char rebase_head[PATH_MAX];
    _join(rebase_head, sizeof(rebase_head), rebased, ".git/REBASE_HEAD");
    CHECK(filesystem::exists(rebase_head) && _operation_of(context, second, &state) && state.operation == operation_t::none);

    // 4. A cherry-pick of two, the first conflicting: an empty resolution, then skipped; a revert aborted.
    char picked[PATH_MAX];
    CHECK(_repository("operation-pick", picked, sizeof(picked)));
    const char *side[] = {"switch", "-q", "-c", "side"};
    CHECK(_git(picked, side, PYCO_COUNT_OF(side)) == 0 && _commit_file(picked, "file.txt", "s1\n", "s1") && _commit_file(picked, "other.txt", "y\n", "s2") &&
          _rev_of(picked, "side~1", other, sizeof(other)));
    CHECK(_git(picked, to_main, PYCO_COUNT_OF(to_main)) == 0 && _commit_file(picked, "file.txt", "main\n", "m"));
    const char *pick[] = {"cherry-pick", "side~1", "side"};
    CHECK(_git(picked, pick, PYCO_COUNT_OF(pick)) != 0);
    git::repository_t third = git::open(context, picked, nullptr, nullptr, {.trusted = true});
    CHECK(_operation_of(context, third, &state) && state.operation == operation_t::cherry_pick && strcmp(state.incoming, other) == 0);
    _join(text, sizeof(text), picked, "file.txt");
    CHECK(filesystem::write_text(text, "main\n") && _git(picked, add, PYCO_COUNT_OF(add)) == 0); // HEAD's own: nothing changed
    CHECK(_operated(context, git::operation_continue(context, third, operation_t::cherry_pick), &answer) && answer.refusal == operation_refusal_t::empty && answer.after.operation == operation_t::cherry_pick);
    CHECK(_operated(context, git::operation_skip(context, third, operation_t::cherry_pick), &answer) && answer.refusal == operation_refusal_t::none && answer.after.operation == operation_t::none);
    CHECK(_subject_is(picked, "HEAD", "s2") && _subject_is(picked, "HEAD~1", "m") && _subject_is(picked, "HEAD~2", "first"));
    // ... a revert of `m` on top of a later change to its line: in conflict, then aborted.
    CHECK(_commit_file(picked, "file.txt", "later\n", "later") && _rev_of(picked, "HEAD", head, sizeof(head)));
    const char *revert[] = {"revert", "--no-edit", "HEAD~2"};
    CHECK(_git(picked, revert, PYCO_COUNT_OF(revert)) != 0);
    CHECK(_operation_of(context, third, &state) && state.operation == operation_t::revert && state.incoming[0]);
    CHECK(_operated(context, git::operation_abort(context, third, operation_t::revert), &answer) && answer.refusal == operation_refusal_t::none && answer.after.operation == operation_t::none);
    CHECK(_rev_of(picked, "HEAD", name, sizeof(name)) && strcmp(name, head) == 0 && _file_is(picked, "file.txt", "later\n"));

    // 5. The guards. Another operation named, and a merge's skip: nothing ran.
    CHECK(_git(merged, merge, PYCO_COUNT_OF(merge)) != 0);
    CHECK(_operated(context, git::operation_abort(context, repository, operation_t::rebase), &answer) && answer.refusal == operation_refusal_t::changed && strstr(answer.words, "a merge is in progress"));
    CHECK(_operated(context, git::operation_skip(context, repository, operation_t::merge), &answer) && answer.refusal == operation_refusal_t::no_skip);
    CHECK(!handle_is_valid(git::operation_abort(context, repository, operation_t::none).handle) && strstr(error(), "no operation named"));
    // ... untrusted: every door refused before anything starts, and the state still read.
    git::repository_t untrusted = git::open(context, merged);
    CHECK(!handle_is_valid(git::operation_abort(context, untrusted, operation_t::merge).handle) && strstr(error(), "not trusted"));
    CHECK(!handle_is_valid(git::operation_continue(context, untrusted, operation_t::merge).handle) && !handle_is_valid(git::operation_skip(context, untrusted, operation_t::merge).handle));
    CHECK(_operation_of(context, untrusted, &state) && state.operation == operation_t::merge && strcmp(state.incoming, merge_other) == 0);
    git::close(context, untrusted);
    CHECK(_operated(context, git::operation_abort(context, repository, operation_t::merge), &answer) && answer.refusal == operation_refusal_t::none);
    // ... files not of their form: a MERGE_HEAD that names no object is a merge with none; a FIFO there is a merge too,
    //     read at once - never waited on - with none.
    char merge_head[PATH_MAX];
    _join(merge_head, sizeof(merge_head), merged, ".git/MERGE_HEAD");
    CHECK(filesystem::write_text(merge_head, "not an object name\n") && _operation_of(context, repository, &state) && state.operation == operation_t::merge && !state.incoming[0]);
    filesystem::remove(merge_head);
    CHECK(mkfifo(merge_head, 0644) == 0);
    struct stat facts = {};
    CHECK(lstat(merge_head, &facts) == 0 && S_ISFIFO(facts.st_mode)); // a FIFO no writer holds: a plain open of it would wait for ever
    float64_t began = now();
    CHECK(_operation_of(context, repository, &state) && state.operation == operation_t::merge && !state.incoming[0] && now() - began < 10.0);
    filesystem::remove(merge_head);
    // ... one the person may not read - a root-run git's - is there: a merge with no object name, the status not failed.
    CHECK(filesystem::write_text(merge_head, "0123456789abcdef0123456789abcdef01234567\n") && chmod(merge_head, 0) == 0);
    CHECK(_operation_of(context, repository, &state) && state.operation == operation_t::merge && !state.incoming[0]);
    CHECK(chmod(merge_head, 0644) == 0);
    filesystem::remove(merge_head);
    // ... a hand-made rebase-merge/: a head-name's control byte escaped, a count that is no number not said.
    char folder[PATH_MAX];
    _join(folder, sizeof(folder), merged, ".git/rebase-merge");
    CHECK(filesystem::make_directory(folder));
    _join(text, sizeof(text), folder, "head-name");
    CHECK(filesystem::write_text(text, "refs/heads/a\x01"
                                       "b\n"));
    _join(text, sizeof(text), folder, "msgnum");
    CHECK(filesystem::write_text(text, "2x\n"));
    _join(text, sizeof(text), folder, "end");
    CHECK(filesystem::write_text(text, "99999999999\n")); // past UINT32_MAX
    CHECK(_operation_of(context, repository, &state) && state.operation == operation_t::rebase && strcmp(state.head_name, "refs/heads/a\\x01b") == 0 && state.step == 0 && state.steps == 0);
    CHECK(filesystem::remove_recursive(folder) && _operation_of(context, repository, &state) && state.operation == operation_t::none);

    // The pure rules on bytes of their own.
    char object[65];
    git::_operation_object("0123456789abcdef0123456789abcdef01234567\n", 41, 40, object);
    CHECK(strcmp(object, "0123456789abcdef0123456789abcdef01234567") == 0);
    git::_operation_object("0123456789abcdeg0123456789abcdef01234567\n", 41, 40, object);
    CHECK(object[0] == 0); // a byte that is no hex
    git::_operation_object("0123456789abcdef0123456789abcdef0123456\n", 40, 40, object);
    CHECK(object[0] == 0); // one short
    CHECK(git::_operation_count("12\n", 3) == 12 && git::_operation_count("4294967295\n", 11) == UINT32_MAX && git::_operation_count("4294967296\n", 11) == 0 && git::_operation_count("", 0) == 0);
    const char *todo = "# a comment\n\npick 1a2b subject\nrevert 3c4d other\n";
    CHECK(git::_operation_todo(todo, strlen(todo)) == operation_t::cherry_pick && git::_operation_todo("revert 1a2b x\n", 14) == operation_t::revert && git::_operation_todo("exec ls\n", 8) == operation_t::none);

    git::close(context, repository);
    git::close(context, second);
    git::close(context, third);
    for (uint32_t index = 0; index < PYCO_COUNT_OF(editor_variables); index++)
    {
        if (kept_editors[index])
        {
            setenv(editor_variables[index], kept_editors[index], 1);
            free(g_allocator, kept_editors[index], strlen(kept_editors[index]) + 1);
        }
    }
}

// **A conflicted file's side taken whole, or its markers made again**: ours, still unmerged, then staged; the markers
// put back after the stage, unmerged again; theirs; and refused with nothing done - git itself first shown throwing an
// edited ordinary path's edits away - a path in no conflict (for a side, and for the markers), the deleted side of a
// modify/delete, a list with one such path among conflicted ones; untrusted, no path, no side; and the pure check.
static bool _checked_out(git::context_t context, git::request_t asked, git::conflict_checkout_t *answer)
{
    *answer = {};
    return handle_is_valid(asked.handle) && git::wait(context, asked, 60.0) && git::take(context, asked, answer);
}

// `path` has an entry of ls-files -u: it is in conflict.
static bool _unmerged(const char *root, const char *path)
{
    const char *list[] = {"ls-files", "-u", "--", path};
    char said[256] = {};
    return _git(root, list, PYCO_COUNT_OF(list), said, sizeof(said)) == 0 && said[0];
}

static void test_conflict_checkout(git::context_t context)
{
    using git::checkout_refusal_t;
    using git::conflict_side_t;
    git::conflict_checkout_t answer = {};
    char root[PATH_MAX];
    char path[PATH_MAX];
    CHECK(_repository("conflict-checkout", root, sizeof(root)));
    // file.txt changed on both sides; gone.txt changed on main and deleted on `other`; plain.txt in no conflict.
    const char *add_all[] = {"add", "-A"};
    const char *commit_all[] = {"commit", "-q", "-a", "-m", "both"};
    const char *create[] = {"switch", "-q", "-c", "other"};
    const char *back[] = {"switch", "-q", "main"};
    const char *remove_gone[] = {"rm", "-q", "gone.txt"};
    const char *merge[] = {"merge", "-q", "other"};
    _join(path, sizeof(path), root, "gone.txt");
    CHECK(filesystem::write_text(path, "gone\n"));
    _join(path, sizeof(path), root, "plain.txt");
    CHECK(filesystem::write_text(path, "plain\n") && _git(root, add_all, PYCO_COUNT_OF(add_all)) == 0 && _git(root, commit_all, PYCO_COUNT_OF(commit_all)) == 0);
    _join(path, sizeof(path), root, "file.txt");
    CHECK(_git(root, create, PYCO_COUNT_OF(create)) == 0 && filesystem::write_text(path, "theirs\n") && _git(root, remove_gone, PYCO_COUNT_OF(remove_gone)) == 0 &&
          _git(root, commit_all, PYCO_COUNT_OF(commit_all)) == 0);
    CHECK(_git(root, back, PYCO_COUNT_OF(back)) == 0 && filesystem::write_text(path, "ours\n"));
    _join(path, sizeof(path), root, "gone.txt");
    CHECK(filesystem::write_text(path, "changed\n") && _git(root, commit_all, PYCO_COUNT_OF(commit_all)) == 0);
    CHECK(_git(root, merge, PYCO_COUNT_OF(merge)) != 0 && _unmerged(root, "file.txt") && _unmerged(root, "gone.txt") && !_unmerged(root, "plain.txt"));
    git::repository_t repository = git::open(context, root, nullptr, nullptr, {.trusted = true});
    CHECK(git::is_valid(context, repository));
    const string_t file[] = {string("file.txt")};
    const string_t gone[] = {string("gone.txt")};
    const string_t plain[] = {string("plain.txt")};
    const string_t mixed[] = {string("file.txt"), string("plain.txt")};

    // 1. ours: the file written, still unmerged - the door marks nothing resolved - then staged by the app.
    CHECK(_checked_out(context, git::conflict_checkout(context, repository, file, 1, conflict_side_t::ours), &answer) && answer.refusal == checkout_refusal_t::none);
    CHECK(_file_is(root, "file.txt", "ours\n") && _unmerged(root, "file.txt"));
    CHECK(_wrote(context, git::stage(context, repository, file, 1)) && !_unmerged(root, "file.txt"));
    // 2. the markers put back after the stage, from git's resolve-undo: unmerged again.
    CHECK(_checked_out(context, git::conflict_checkout(context, repository, file, 1, conflict_side_t::markers), &answer) && answer.refusal == checkout_refusal_t::none);
    CHECK(_unmerged(root, "file.txt") && !_file_is(root, "file.txt", "ours\n"));
    const char *first_line[] = {"show", ":1:file.txt"}; // the base is back in the index
    char said[256] = {};
    CHECK(_git(root, first_line, PYCO_COUNT_OF(first_line), said, sizeof(said)) == 0 && strcmp(said, "one") == 0);
    // 3. theirs.
    CHECK(_checked_out(context, git::conflict_checkout(context, repository, file, 1, conflict_side_t::theirs), &answer) && answer.refusal == checkout_refusal_t::none);
    CHECK(_file_is(root, "file.txt", "theirs\n") && _unmerged(root, "file.txt"));

    // 4. Refused, nothing done. First shown: git given a path in no conflict replaces it from the index, the person's
    //    edits gone, exit 0 - what the check is for.
    _join(path, sizeof(path), root, "plain.txt");
    const char *git_ours[] = {"checkout", "--ours", "--", "plain.txt"};
    CHECK(filesystem::write_text(path, "edited\n") && _git(root, git_ours, PYCO_COUNT_OF(git_ours)) == 0 && _file_is(root, "plain.txt", "plain\n"));
    CHECK(filesystem::write_text(path, "edited\n"));
    CHECK(_checked_out(context, git::conflict_checkout(context, repository, plain, 1, conflict_side_t::theirs), &answer) && answer.refusal == checkout_refusal_t::not_unmerged && strstr(answer.words, "'plain.txt'"));
    CHECK(_checked_out(context, git::conflict_checkout(context, repository, plain, 1, conflict_side_t::markers), &answer) && answer.refusal == checkout_refusal_t::not_unmerged);
    CHECK(_file_is(root, "plain.txt", "edited\n"));
    CHECK(_checked_out(context, git::conflict_checkout(context, repository, gone, 1, conflict_side_t::theirs), &answer) && answer.refusal == checkout_refusal_t::no_side && strstr(answer.words, "their version"));
    CHECK(_file_is(root, "gone.txt", "changed\n"));
    CHECK(_checked_out(context, git::conflict_checkout(context, repository, mixed, 2, conflict_side_t::ours), &answer) && answer.refusal == checkout_refusal_t::not_unmerged && strstr(answer.words, "'plain.txt'"));
    CHECK(_file_is(root, "file.txt", "theirs\n") && _file_is(root, "plain.txt", "edited\n")); // the conflicted one untouched too
    // ... ours of gone.txt is main's change: allowed.
    CHECK(_checked_out(context, git::conflict_checkout(context, repository, gone, 1, conflict_side_t::ours), &answer) && answer.refusal == checkout_refusal_t::none && _file_is(root, "gone.txt", "changed\n"));

    // 5. Refused at the door: an untrusted handle, no path, an empty one, a side that is no enumerator.
    git::repository_t untrusted = git::open(context, root);
    CHECK(!handle_is_valid(git::conflict_checkout(context, untrusted, file, 1, conflict_side_t::ours).handle) && strstr(error(), "not trusted"));
    git::close(context, untrusted);
    CHECK(!handle_is_valid(git::conflict_checkout(context, repository, file, 0, conflict_side_t::ours).handle) && strstr(error(), "no path"));
    const string_t empty[] = {string("")};
    CHECK(!handle_is_valid(git::conflict_checkout(context, repository, empty, 1, conflict_side_t::ours).handle) && strstr(error(), "empty path"));
    CHECK(!handle_is_valid(git::conflict_checkout(context, repository, file, 1, (conflict_side_t)7).handle) && strstr(error(), "no enumerator"));
    const char *abort_merge[] = {"merge", "--abort"};
    CHECK(_git(root, abort_merge, PYCO_COUNT_OF(abort_merge)) == 0);
    git::close(context, repository);

    // The pure check on records of its own: a stage per side, resolve-undo for the markers, a record not its form.
    char words[256];
    const char unmerged_records[] = "100644 aaaa 1\tf\0"
                                    "100644 bbbb 2\tf\0"
                                    "100644 cccc 3\tf\0"
                                    "100644 dddd 1\td\0"
                                    "100644 eeee 2\td\0";
    string_t unmerged = {unmerged_records, sizeof(unmerged_records) - 1};
    const char resolved_records[] = "100644 aaaa 1\tr\0";
    string_t resolved = {resolved_records, sizeof(resolved_records) - 1};
    CHECK(git::_checkout_check(unmerged, {}, string_t{"f\0d", 4}, 2, conflict_side_t::ours, words, sizeof(words)) == checkout_refusal_t::none);
    CHECK(git::_checkout_check(unmerged, {}, string_t{"f\0d", 4}, 2, conflict_side_t::theirs, words, sizeof(words)) == checkout_refusal_t::no_side && strstr(words, "'d'"));
    CHECK(git::_checkout_check(unmerged, resolved, string_t{"r", 2}, 1, conflict_side_t::markers, words, sizeof(words)) == checkout_refusal_t::none);
    CHECK(git::_checkout_check(unmerged, {}, string_t{"r", 2}, 1, conflict_side_t::ours, words, sizeof(words)) == checkout_refusal_t::not_unmerged);
    CHECK(git::_checkout_check(unmerged, resolved, string_t{"f\x01", 3}, 1, conflict_side_t::markers, words, sizeof(words)) == checkout_refusal_t::not_unmerged && strstr(words, "\\x01"));
    const char broken[] = "100644 aaaa f\0";
    CHECK(git::_checkout_check({broken, sizeof(broken) - 1}, {}, string_t{"f", 2}, 1, conflict_side_t::ours, words, sizeof(words)) == checkout_refusal_t::failed);
}

static void test_whole_writes(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("whole-writes", root, sizeof(root)));
    const char *branch[] = {"branch", "slow"};
    CHECK(_git(root, branch, PYCO_COUNT_OF(branch)) == 0);
    char hooks[PATH_MAX];
    char hook[PATH_MAX];
    char mark[PATH_MAX];
    char lock_file[PATH_MAX];
    _join(hooks, sizeof(hooks), root, ".git/hooks");
    _join(hook, sizeof(hook), hooks, "post-checkout");
    _join(mark, sizeof(mark), g_scratch, "whole-writes-mark");
    _join(lock_file, sizeof(lock_file), root, ".git/index.lock");
    filesystem::make_directory(hooks);
    char text[PATH_MAX + 64];
    snprintf(text, sizeof(text), "#!/bin/sh\nsleep 1\necho done > '%s'\n", mark);
    _script(hook, text);
    const char *back[] = {"switch", "-q", "main"};

    // 1. Cancelled: the answer let go at once, the switch run on - counted until it ends, by the context and by its own
    //    repository, and not by another repository of the same context.
    filesystem::remove(mark);
    char elsewhere[PATH_MAX];
    CHECK(_repository("whole-writes-other", elsewhere, sizeof(elsewhere)));
    git::context_t own = git::create({.allocator = g_allocator});
    git::repository_t repository = git::open(own, root, nullptr, nullptr, {.trusted = true});
    git::repository_t other = git::open(own, elsewhere, nullptr, nullptr, {.trusted = true});
    git::request_t asked = git::switch_to(own, repository, string("slow"));
    CHECK(handle_is_valid(asked.handle));
    git::cancel(own, asked);
    CHECK(git::unfinished(own) == 1 && !git::done(own, asked) && !filesystem::exists(mark));
    CHECK(git::unfinished(own, repository) == 1 && git::unfinished(own, other) == 0 && git::unfinished(own, git::repository_t{}) == 0);
    float64_t until = now() + 30.0;
    while (git::unfinished(own) > 0 && now() < until)
    {
        thread_sleep(20);
    }
    CHECK(git::unfinished(own) == 0 && git::unfinished(own, repository) == 0 && filesystem::exists(mark) && _head_is(root, "slow") && !filesystem::exists(lock_file));
    git::close(own, other);

    // 2. The context destroyed while it runs: destroy waits for it.
    CHECK(_git(root, back, PYCO_COUNT_OF(back)) == 0 && _head_is(root, "main"));
    filesystem::remove(mark);
    asked = git::switch_to(own, repository, string("slow"));
    CHECK(handle_is_valid(asked.handle) && git::unfinished(own) == 1);
    git::destroy(own);
    CHECK(filesystem::exists(mark) && _head_is(root, "slow") && !filesystem::exists(lock_file));

    // 3. Its repository closed while it runs: close waits for it, then its answer goes in close's words.
    CHECK(_git(root, back, PYCO_COUNT_OF(back)) == 0 && _head_is(root, "main"));
    filesystem::remove(mark);
    repository = git::open(context, root, nullptr, nullptr, {.trusted = true});
    asked = git::switch_to(context, repository, string("slow"));
    CHECK(handle_is_valid(asked.handle));
    git::close(context, repository);
    CHECK(filesystem::exists(mark) && _head_is(root, "slow") && !filesystem::exists(lock_file));
    CHECK(!git::take(context, asked) && strstr(error(), "its repository was closed"));
    CHECK(git::unfinished(context) == 0);
    filesystem::remove(mark);

    // 4. A commit cancelled while its pre-commit hook sleeps, between taking index.lock and its rename: it runs on, the
    //    commit is there after, and no lock is left - every index write is whole.
    char pre_commit[PATH_MAX];
    char file[PATH_MAX];
    _join(pre_commit, sizeof(pre_commit), hooks, "pre-commit");
    _join(file, sizeof(file), root, "file.txt");
    _script(pre_commit, "#!/bin/sh\nsleep 1\n");
    const char *add[] = {"add", "file.txt"};
    CHECK(filesystem::write_text(file, "committed while cancelled\n") && _git(root, add, PYCO_COUNT_OF(add)) == 0);
    repository = git::open(context, root, nullptr, nullptr, {.trusted = true});
    asked = git::commit(context, repository, string("cancelled, and done"));
    CHECK(handle_is_valid(asked.handle));
    git::cancel(context, asked);
    CHECK(git::unfinished(context) == 1 && !git::done(context, asked));
    until = now() + 30.0;
    while (git::unfinished(context) > 0 && now() < until)
    {
        thread_sleep(20);
    }
    char subject[256] = {};
    const char *last[] = {"log", "-1", "--format=%s"};
    CHECK(git::unfinished(context) == 0 && !filesystem::exists(lock_file));
    CHECK(_git(root, last, PYCO_COUNT_OF(last), subject, sizeof(subject)) == 0 && strcmp(subject, "cancelled, and done") == 0);
    git::close(context, repository);
}

// **A commit of what is staged** (pyco_git B), on a trusted handle:
// - made, its message as typed - its "# kept" line kept, git's cleanup for a file's message - and read back by log;
// - refused in git's words, nothing made: nothing staged in a clean tree ("nothing to commit") and with only unstaged
//   changes ("no changes added to commit") - both said on git's output, its last line - an empty message and one of
//   blanks ("empty commit message"), and the project's pre-commit hook refusing (its own first line);
// - refused at the door: a message with a zero byte, and an untrusted handle - each with no commit made.
static void test_commit(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("commit-made", root, sizeof(root)));
    git::repository_t repository = git::open(context, root, nullptr, nullptr, {.trusted = true});
    CHECK(git::is_valid(context, repository));
    char subjects[4][64] = {};
    char text[1024];
    const char *body[] = {"log", "-1", "--format=%B"};

    // Nothing staged: a clean tree, then a change not staged.
    CHECK(!_wrote(context, git::commit(context, repository, string("nothing"))) && strstr(error(), "nothing to commit"));
    char path[PATH_MAX];
    _join(path, sizeof(path), root, "file.txt");
    CHECK(filesystem::write_text(path, "two\n"));
    CHECK(!_wrote(context, git::commit(context, repository, string("unstaged"))) && strstr(error(), "no changes added to commit"));

    // Made, then read back.
    string_t staged_path[] = {string("file.txt")};
    CHECK(_wrote(context, git::stage(context, repository, staged_path, 1)));
    CHECK(_wrote(context, git::commit(context, repository, string("second\n\nits body\n# kept\n"))));
    CHECK(_log_of(context, repository, subjects, 4) == 2 && strcmp(subjects[0], "second") == 0 && strcmp(subjects[1], "first") == 0);
    CHECK(_git_lines(root, body, PYCO_COUNT_OF(body), text, sizeof(text)) == 0 && strcmp(text, "second||its body|# kept||") == 0);

    // An empty message and one of blanks, with a change staged: refused, nothing made.
    CHECK(filesystem::write_text(path, "three\n") && _wrote(context, git::stage(context, repository, staged_path, 1)));
    CHECK(!_wrote(context, git::commit(context, repository, {})) && strstr(error(), "empty commit message"));
    CHECK(!_wrote(context, git::commit(context, repository, string("  \n\n"))) && strstr(error(), "empty commit message"));

    // The project's pre-commit hook runs on a trusted handle, and its refusal is its own words.
    char hook[PATH_MAX];
    snprintf(hook, sizeof(hook), "%s/.git/hooks", root);
    filesystem::make_directory(hook);
    snprintf(hook, sizeof(hook), "%s/.git/hooks/pre-commit", root);
    _script(hook, "#!/bin/sh\necho 'the lint said no' >&2\nexit 1\n");
    CHECK(!_wrote(context, git::commit(context, repository, string("hooked"))) && strstr(error(), "the lint said no"));
    unlink(hook);

    // The door's refusals: a zero byte, and an untrusted handle - git never started, nothing made.
    CHECK(!handle_is_valid(git::commit(context, repository, string_t{"a\0b", 3}).handle) && strstr(error(), "zero byte"));
    git::repository_t untrusted = git::open(context, root);
    CHECK(git::is_valid(context, untrusted) && !handle_is_valid(git::commit(context, untrusted, string("untrusted")).handle) && strstr(error(), "not trusted"));
    git::close(context, untrusted);
    CHECK(_log_of(context, repository, subjects, 4) == 2 && strcmp(subjects[0], "second") == 0);
    git::close(context, repository);
}

// A FIFO no one writes, in the suite's scratch under `fifos` (never walked by another case): opened for reading, it
// holds its opener until a writer comes. Removed by the case that made it.
static void _fifo(const char *name, char *path, size_t capacity)
{
    char directory[PATH_MAX];
    _join(directory, sizeof(directory), g_scratch, "fifos");
    filesystem::make_directory(directory);
    _join(path, capacity, directory, name);
    unlink(path);
    CHECK(mkfifo(path, 0600) == 0);
}

// **A partial clone's lazy fetch starts nothing**: an object the clone lacks, asked through pyco base's
// git, is answered as absent - no fetch tried, the upload-pack program the clone's config names never run. Its mark is
// first shown seen with no seam in the library: the suite's own git (the fixtures', which carries no stops) asked for
// one blob leaves the mark and fetches it. Then pyco base's git, under the stops: a blob answers `missing`, and is
// still absent after (asked with `--no-lazy-fetch`, since a plain `cat-file -e` would fetch it); a blame of a lacking
// blob fails in git's words, and so does a status of a clone lacking its trees - each with no mark.
static void test_lazy_fetch_stopped(git::context_t context)
{
    char mark[PATH_MAX];
    _join(mark, sizeof(mark), g_scratch, "lazy-fetch-ran");
    _marked(mark);
    char origin[PATH_MAX];
    CHECK(_repository("lazy-origin", origin, sizeof(origin)));
    char path[PATH_MAX];
    const char *names[] = {"far.txt", "farther.txt", "farthest.txt"};
    for (uint32_t index = 0; index < PYCO_COUNT_OF(names); index++)
    {
        _join(path, sizeof(path), origin, names[index]);
        CHECK(filesystem::write_text(path, names[index]));
    }
    const char *allow[] = {"config", "uploadpack.allowFilter", "true"};
    CHECK(_commit_all(origin, "far") && _git(origin, allow, PYCO_COUNT_OF(allow)) == 0);
    char url[PATH_MAX + 8];
    snprintf(url, sizeof(url), "file://%s", origin);
    char program[PATH_MAX];
    _join(program, sizeof(program), g_scratch, "lazy-upload-pack");
    _marking_program(program, mark, "exec git upload-pack \"$@\"");
    char quoted[PATH_MAX + 2];
    _for_shell(quoted, sizeof(quoted), program);
    const char *upload_pack[] = {"config", "remote.origin.uploadpack", quoted};

    char partial[PATH_MAX];
    _join(partial, sizeof(partial), g_scratch, "lazy-blobs");
    const char *clone[] = {"clone", "-q", "--filter=blob:none", "--no-checkout", url, partial};
    CHECK(_git(g_scratch, clone, PYCO_COUNT_OF(clone)) == 0 && _git(partial, upload_pack, PYCO_COUNT_OF(upload_pack)) == 0);
    char far[96], farther[96], farthest[96];
    CHECK(_object_of(partial, "HEAD:far.txt", far, sizeof(far)) && _object_of(partial, "HEAD:farther.txt", farther, sizeof(farther)) && _object_of(partial, "HEAD:farthest.txt", farthest, sizeof(farthest)));
    // shown: the fixtures' git fetches `far`, and the mark is left
    const char *plain[] = {"cat-file", "-p", far};
    CHECK(_git(partial, plain, PYCO_COUNT_OF(plain)) == 0 && _marked(mark));

    // a blob: missing, nothing fetched
    git::repository_t repository = git::open(context, partial);
    git::blob_t blob = {};
    CHECK(_blob_of(context, repository, farther, &blob) && blob.missing);
    git::close(&blob);
    const char *absent[] = {"--no-lazy-fetch", "cat-file", "-e", farther};
    CHECK(!_marked(mark) && _git(partial, absent, PYCO_COUNT_OF(absent)) != 0);
    // GIT_ALLOW_PROTOCOL alone - the fixed list less GIT_NO_LAZY_FETCH and the bundleURI pair (its key inert), as a git
    // older than 2.45 reads it: the transport refused before its program starts, no mark
    char real[PATH_MAX];
    char version[128];
    CHECK(_real_git(real, sizeof(real), version, sizeof(version)));
    char hooks[PATH_MAX + 32];
    snprintf(hooks, sizeof(hooks), "GIT_CONFIG_VALUE_2=%s", real);
    git::_environment_t stops = {};
    git::_environment_make(nullptr, hooks, nullptr, &stops);
    const char *allow_alone[git::_ENVIRONMENT_FIXED + 2 * git::_CONFIG_PAIRS] = {};
    uint32_t allow_count = 0;
    bool lazy_left = false;
    for (uint32_t index = 0; index < stops.count; index++)
    {
        bool lazy = strcmp(stops.entries[index], "GIT_NO_LAZY_FETCH=1") == 0;
        lazy_left = lazy_left || lazy;
        allow_alone[allow_count++] = lazy ? "GIT_NO_LAZY_FETCH" : strcmp(stops.entries[index], "GIT_CONFIG_KEY_3=fetch.bundleURI") == 0 ? "GIT_CONFIG_KEY_3=pyco.unused"
                                                                                                                                        : stops.entries[index];
    }
    const char *refetch[] = {"cat-file", "-p", farthest};
    CHECK(lazy_left && _git_in(partial, refetch, PYCO_COUNT_OF(refetch), allow_alone, allow_count) != 0 && !_marked(mark));

    // a blame of a lacking blob: fails in git's words
    git::blame_t blame = {};
    CHECK(!_blame_of(context, repository, "farthest.txt", &blame) && strstr(error(), "git::blame") && !_marked(mark));
    git::close(&blame); // nothing when it failed; what was answered when the stop did not hold
    git::close(context, repository);

    // a status of a clone lacking its trees: fails in git's words
    char trees[PATH_MAX];
    _join(trees, sizeof(trees), g_scratch, "lazy-trees");
    const char *clone_trees[] = {"clone", "-q", "--filter=tree:0", "--no-checkout", url, trees};
    CHECK(_git(g_scratch, clone_trees, PYCO_COUNT_OF(clone_trees)) == 0 && _git(trees, upload_pack, PYCO_COUNT_OF(upload_pack)) == 0);
    git::status_t status = {};
    CHECK(!_status_of(context, trees, &status) && strstr(error(), "git::status") && !_marked(mark));
    git::close(&status);
}

// **blame runs no program a repository names, and opens no file it names for revisions to ignore**:
// `diff.<driver>.textconv` a marking program over `*.t`, first shown run by the fixtures' plain blame; pyco base's
// blame answers every line and leaves no mark. Then `blame.ignoreRevsFile` a FIFO no one writes - which a blame that
// opened it would wait on to its stall limit: answered within that limit.
static void test_blame_programs_stopped()
{
    char mark[PATH_MAX];
    _join(mark, sizeof(mark), g_scratch, "blame-program-ran");
    _marked(mark);
    char root[PATH_MAX];
    CHECK(_repository("textconv", root, sizeof(root)));
    char path[PATH_MAX];
    _join(path, sizeof(path), root, ".gitattributes");
    CHECK(filesystem::write_text(path, "*.t diff=marking\n"));
    _join(path, sizeof(path), root, "a.t");
    CHECK(filesystem::write_text(path, "one\ntwo\n") && _commit_all(root, "converted"));
    char program[PATH_MAX];
    _join(program, sizeof(program), g_scratch, "textconv-marker");
    _marking_program(program, mark, "cat \"$1\"");
    char quoted[PATH_MAX + 2];
    _for_shell(quoted, sizeof(quoted), program);
    const char *textconv[] = {"config", "diff.marking.textconv", quoted};
    CHECK(_git(root, textconv, PYCO_COUNT_OF(textconv)) == 0);
    const char *plain[] = {"blame", "--porcelain", "a.t"};
    CHECK(_git(root, plain, PYCO_COUNT_OF(plain)) == 0 && _marked(mark)); // shown: plain blame runs it

    git::context_t quick = git::create({.allocator = g_allocator, .command_seconds = 3.0});
    git::repository_t repository = git::open(quick, root);
    git::blame_t blame = {};
    CHECK(_blame_of(quick, repository, "a.t", &blame) && _covers(blame, 2));
    git::close(&blame);
    CHECK(!_marked(mark));

    char fifo[PATH_MAX];
    _fifo("ignore-revs", fifo, sizeof(fifo));
    const char *ignore_revs[] = {"config", "blame.ignoreRevsFile", fifo};
    CHECK(_git(root, ignore_revs, PYCO_COUNT_OF(ignore_revs)) == 0);
    float64_t began = now();
    CHECK(_blame_of(quick, repository, "a.t", &blame) && _covers(blame, 2) && now() - began < 3.0);
    git::close(&blame);
    git::close(quick, repository);
    git::destroy(quick);
    unlink(fifo);
}

// **log opens no mailmap file a repository names**: `mailmap.file` a FIFO no one writes, which a log
// that opened it would wait on to its stall limit. Answered within it - and the work tree's own `.mailmap` still maps
// the author, as an app shows it.
static void test_mailmap_file_stopped()
{
    char root[PATH_MAX];
    CHECK(_repository("mailmapped", root, sizeof(root)));
    char path[PATH_MAX];
    _join(path, sizeof(path), root, ".mailmap");
    CHECK(filesystem::write_text(path, "Mapped Name <author@example.com>\n"));
    char fifo[PATH_MAX];
    _fifo("mailmap", fifo, sizeof(fifo));
    const char *named[] = {"config", "mailmap.file", fifo};
    CHECK(_git(root, named, PYCO_COUNT_OF(named)) == 0);

    git::context_t quick = git::create({.allocator = g_allocator, .command_seconds = 3.0});
    git::repository_t repository = git::open(quick, root);
    float64_t began = now();
    git::request_t asked = git::log(quick, repository);
    git::log_t log = {};
    CHECK(git::wait(quick, asked, 30.0) && git::take(quick, asked, &log) && log.commit_count == 1 && _text_is(log.commits[0].author, "Mapped Name") && now() - began < 3.0);
    git::close(&log);
    git::close(quick, repository);
    git::destroy(quick);
    unlink(fifo);
}

// **A submodule's git carries the stops**: a populated submodule whose own config names a
// `core.fsmonitor` program. The fixtures' git's status of the superproject enters it and runs the program - shown,
// the mark; pyco base's status of it leaves none: git hands its configuration pairs to a submodule's git.
static void test_submodule_stops(git::context_t context)
{
    char mark[PATH_MAX];
    _join(mark, sizeof(mark), g_scratch, "submodule-program-ran");
    _marked(mark);
    char origin[PATH_MAX];
    CHECK(_repository("stops-sub-origin", origin, sizeof(origin)));
    char root[PATH_MAX];
    CHECK(_repository("stops-super", root, sizeof(root)));
    const char *add[] = {"-c", "protocol.file.allow=always", "submodule", "add", "-q", origin, "sub"};
    CHECK(_git(root, add, PYCO_COUNT_OF(add)) == 0 && _commit_all(root, "sub"));
    char program[PATH_MAX];
    _join(program, sizeof(program), g_scratch, "submodule-monitor");
    _marking_program(program, mark, "exit 1");
    char sub[PATH_MAX];
    _join(sub, sizeof(sub), root, "sub");
    char quoted[PATH_MAX + 2];
    _for_shell(quoted, sizeof(quoted), program);
    const char *monitor[] = {"config", "core.fsmonitor", quoted};
    CHECK(_git(sub, monitor, PYCO_COUNT_OF(monitor)) == 0);
    const char *plain[] = {"status", "--porcelain=v2"};
    CHECK(_git(root, plain, PYCO_COUNT_OF(plain)) == 0 && _marked(mark)); // shown: plain status enters it

    git::status_t status = {};
    CHECK(_status_of(context, root, &status));
    git::close(&status);
    CHECK(!_marked(mark));
}

// **git's words reach a log line with their control bytes escaped**: a stand-in git whose error line
// holds ESC sequences and a backslash, at open. The words hold `\x1b[31m` and `\\`, never a raw ESC that would color or
// move a terminal's text.
static void test_words_escaped()
{
    char real[PATH_MAX];
    char version[128];
    CHECK(_real_git(real, sizeof(real), version, sizeof(version)));
    char program[PATH_MAX];
    _join(program, sizeof(program), g_scratch, "escaping-git");
    char text[512];
    snprintf(text, sizeof(text), "#!/bin/sh\nif [ \"$1\" = version ]; then echo '%s'; exit 0; fi\nprintf 'fatal: \\033[31mred\\033[0m a\\\\b\\n' >&2\nexit 128\n", version);
    _script(program, text);
    git::context_t escaping = git::create({.allocator = g_allocator, .program = program});
    CHECK(git::is_valid(escaping));
    git::repository_t repository = git::open(escaping, g_scratch);
    CHECK(!git::is_valid(escaping, repository) && strstr(error(), "fatal: \\x1b[31mred\\x1b[0m a\\\\b") && !strchr(error(), '\x1b'));
    git::destroy(escaping);
}

// The worktree at `path` in a list, or null.
static const git::worktree_t *_worktree_at(const git::worktrees_t &worktrees, const char *path)
{
    for (uint32_t index = 0; index < worktrees.worktree_count; index++)
    {
        if (_text_is(worktrees.worktrees[index].path, path))
        {
            return &worktrees.worktrees[index];
        }
    }
    return nullptr;
}

// **Worktrees listed, added and removed**: on an existing branch, on a new one, detached; a branch only a remote
// has refused - plain git, first, shown to make one - and leaving no branch; a branch checked out elsewhere, a new
// branch's name taken and a path there and not empty each refused in git's words, leaving nothing; a path starting
// with '-'; removed clean, refused dirty and untracked, removed with WORKTREE_FORCE, refused locked even so; one whose
// directory is gone listed prunable.
static void test_worktrees(git::context_t context)
{
    char origin[PATH_MAX];
    CHECK(_repository("trees-origin", origin, sizeof(origin)));
    const char *remote_only[] = {"branch", "remote-only"};
    const char *guessed[] = {"branch", "guessed"};
    CHECK(_git(origin, remote_only, PYCO_COUNT_OF(remote_only)) == 0 && _git(origin, guessed, PYCO_COUNT_OF(guessed)) == 0);
    char main_tree[PATH_MAX];
    _join(main_tree, sizeof(main_tree), g_scratch, "trees");
    const char *cloning[] = {"clone", "-q", origin, main_tree};
    CHECK(_git(g_scratch, cloning, PYCO_COUNT_OF(cloning)) == 0);
    char root[PATH_MAX];
    CHECK(realpath(main_tree, root) != nullptr);
    const char *local[] = {"branch", "local"};
    CHECK(_git(root, local, PYCO_COUNT_OF(local)) == 0);
    char place[PATH_MAX];

    // plain git, shown: "add <path> guessed" makes refs/heads/guessed from origin's
    const char *plain_add[] = {"worktree", "add", "-q", "--", "../plain-guess", "guessed"};
    const char *has_guessed[] = {"show-ref", "--verify", "--quiet", "refs/heads/guessed"};
    CHECK(_git(root, plain_add, PYCO_COUNT_OF(plain_add)) == 0 && _git(root, has_guessed, PYCO_COUNT_OF(has_guessed)) == 0);

    git::repository_t repository = git::open(context, root);
    // the existing-branch form on a branch only the remote has: refused, no branch made, no directory
    CHECK(!_wrote(context, git::worktree_add(context, repository, string("../no-branch"), string("remote-only"))) && strstr(error(), "no branch 'remote-only'"));
    const char *has_remote_only[] = {"show-ref", "--verify", "--quiet", "refs/heads/remote-only"};
    _join(place, sizeof(place), g_scratch, "no-branch");
    CHECK(_git(root, has_remote_only, PYCO_COUNT_OF(has_remote_only)) != 0 && !filesystem::exists(place));
    // on an existing branch, on a new one, detached; a path starting with '-'
    CHECK(_wrote(context, git::worktree_add(context, repository, string("../on-local"), string("local"))));
    CHECK(_wrote(context, git::worktree_add(context, repository, string("../on-new"), {}, string("feature"))));
    char first[96];
    CHECK(_object_of(root, "HEAD", first, sizeof(first)));
    CHECK(_wrote(context, git::worktree_add(context, repository, string("../detached"), {}, {}, string(first), git::WORKTREE_DETACH)));
    CHECK(_wrote(context, git::worktree_add(context, repository, string("-dash"), {}, {}, {}, git::WORKTREE_DETACH)));
    // refused in git's words, each leaving nothing
    CHECK(!_wrote(context, git::worktree_add(context, repository, string("../again"), string("local"))) && strstr(error(), "already"));
    _join(place, sizeof(place), g_scratch, "again");
    CHECK(!filesystem::exists(place));
    CHECK(!_wrote(context, git::worktree_add(context, repository, string("../taken"), {}, string("local"))) && strstr(error(), "already exists"));
    _join(place, sizeof(place), g_scratch, "taken");
    CHECK(!filesystem::exists(place));
    _join(place, sizeof(place), g_scratch, "full");
    filesystem::make_directory(place);
    char inside[PATH_MAX];
    _join(inside, sizeof(inside), place, "kept.txt");
    CHECK(filesystem::write_text(inside, "kept\n"));
    CHECK(!_wrote(context, git::worktree_add(context, repository, string("../full"), {}, {}, {}, git::WORKTREE_DETACH)) && strstr(error(), "already exists"));
    size_t kept_length = 0;
    char *kept = filesystem::read_text(g_allocator, inside, &kept_length);
    CHECK(kept && strcmp(kept, "kept\n") == 0);
    if (kept)
    {
        free(g_allocator, kept, kept_length + 1);
    }
    CHECK(!handle_is_valid(git::worktree_add(context, repository, string("../x"), string("local"), string("new")).handle) && strstr(error(), "one of"));

    // listed
    git::request_t asked = git::worktrees(context, repository);
    git::worktrees_t worktrees = {};
    CHECK(git::wait(context, asked, 30.0) && git::take(context, asked, &worktrees) && worktrees.worktree_count == 6);
    char expected[PATH_MAX];
    _join(place, sizeof(place), g_scratch, "on-local");
    CHECK(realpath(place, expected) != nullptr && _worktree_at(worktrees, expected) && _text_is(_worktree_at(worktrees, expected)->branch, "refs/heads/local"));
    _join(place, sizeof(place), g_scratch, "detached");
    CHECK(realpath(place, expected) != nullptr && _worktree_at(worktrees, expected) && _worktree_at(worktrees, expected)->detached && _text_is(_worktree_at(worktrees, expected)->head, first));
    CHECK(worktrees.worktree_count && _text_is(worktrees.worktrees[0].path, root) && _text_is(worktrees.worktrees[0].branch, "refs/heads/main"));
    git::close(&worktrees);

    // removed: clean; refused dirty and untracked; dirty with WORKTREE_FORCE; locked refused even so
    CHECK(_wrote(context, git::worktree_remove(context, repository, string("../detached"))));
    _join(place, sizeof(place), g_scratch, "detached");
    CHECK(!filesystem::exists(place));
    _join(place, sizeof(place), g_scratch, "on-new/file.txt");
    CHECK(filesystem::write_text(place, "dirty\n"));
    CHECK(!_wrote(context, git::worktree_remove(context, repository, string("../on-new"))) && strstr(error(), "modified or untracked"));
    _join(place, sizeof(place), g_scratch, "on-local/untracked.txt");
    CHECK(filesystem::write_text(place, "untracked\n"));
    CHECK(!_wrote(context, git::worktree_remove(context, repository, string("../on-local"))) && strstr(error(), "modified or untracked"));
    CHECK(_wrote(context, git::worktree_remove(context, repository, string("../on-new"), git::WORKTREE_FORCE)));
    const char *lock[] = {"worktree", "lock", "--reason", "kept\non purpose", "../on-local"};
    CHECK(_git(root, lock, PYCO_COUNT_OF(lock)) == 0);
    CHECK(!_wrote(context, git::worktree_remove(context, repository, string("../on-local"), git::WORKTREE_FORCE)) && strstr(error(), "locked"));
    // a worktree whose directory is gone: listed prunable; the locked one with its reason
    _join(place, sizeof(place), g_scratch, "plain-guess");
    CHECK(filesystem::remove_recursive(place));
    asked = git::worktrees(context, repository);
    CHECK(git::wait(context, asked, 30.0) && git::take(context, asked, &worktrees));
    bool prunable = false;
    bool locked = false;
    for (uint32_t index = 0; index < worktrees.worktree_count; index++)
    {
        prunable = prunable || (worktrees.worktrees[index].prunable && worktrees.worktrees[index].prunable_reason.length > 0);
        locked = locked || (worktrees.worktrees[index].locked && _text_is(worktrees.worktrees[index].locked_reason, "kept\non purpose"));
    }
    CHECK(prunable && locked);
    git::close(&worktrees);
    git::close(context, repository);

    // a write has no time limit: an add that takes longer than command_seconds is done, not killed. Slow by a stand-in
    // git - a hook would be the repository's own program, which no command runs - that answers create's
    // `version` itself, at once, sleeps at `add` alone, and hands everything else to the real git. The one-shots it
    // passes on stay far under the context's 3 s, and the add passes it by a whole second (a 1 s limit
    // on a shell and git's shim was the machine's load to decide)
    char stand_in[PATH_MAX];
    _join(stand_in, sizeof(stand_in), g_scratch, "slow-add-git");
    _script(stand_in, "#!/bin/sh\nif [ \"$1\" = version ]; then echo 'git version 2.50.1'; exit 0; fi\n"
                      "for argument in \"$@\"; do\n  if [ \"$argument\" = add ]; then sleep 4; fi\ndone\nexec git \"$@\"\n");
    git::context_t quick = git::create({.allocator = g_allocator, .program = stand_in, .command_seconds = 3.0});
    git::repository_t slow = git::open(quick, root);
    float64_t began = now();
    CHECK(_wrote(quick, git::worktree_add(quick, slow, string("../slow-add"), {}, {}, {}, git::WORKTREE_DETACH)) && now() - began > 3.5);
    git::close(quick, slow);
    git::destroy(quick);
}

// ---- git's ignore sources ----

// git's default core.excludesFile from the environment's two values (path.c's xdg_config_home), and `git config -z
// --show-origin`'s answer: a file's origin read as its path, any other kept, and answers git never gives refused.
static void test_ignore_sources_rules()
{
    char out[256];
    CHECK(git::_excludes_default("/x", "/h", out, sizeof(out)) && strcmp(out, "/x/git/ignore") == 0);
    CHECK(git::_excludes_default("", "/h", out, sizeof(out)) && strcmp(out, "/h/.config/git/ignore") == 0); // set and empty: HOME's
    CHECK(git::_excludes_default(nullptr, "/h", out, sizeof(out)) && strcmp(out, "/h/.config/git/ignore") == 0);
    CHECK(!git::_excludes_default(nullptr, nullptr, out, sizeof(out)) && out[0] == 0);
    string_t origin = {};
    string_t value = {};
    const char global[] = "file:/home/a/.gitconfig\0/home/a/ignore";
    CHECK(git::_excludes_setting({global, sizeof(global)}, &origin, &value) && _text_is(origin, "/home/a/.gitconfig") && _text_is(value, "/home/a/ignore"));
    const char local[] = "file:.git/config\0rel-ignore";
    CHECK(git::_excludes_setting({local, sizeof(local)}, &origin, &value) && _text_is(origin, ".git/config") && _text_is(value, "rel-ignore"));
    const char command[] = "command line:\0/x";
    CHECK(git::_excludes_setting({command, sizeof(command)}, &origin, &value) && _text_is(origin, "command line:"));
    const char one[] = "file:/a";             // no value
    const char more[] = "file:/a\0/b\0extra"; // something after the value
    const char empty[] = "file:/a\0";         // an empty value
    CHECK(!git::_excludes_setting({one, sizeof(one)}, &origin, &value) && !git::_excludes_setting({more, sizeof(more)}, &origin, &value) && !git::_excludes_setting({empty, sizeof(empty)}, &origin, &value));
}

// The ignore sources asked, waited for and taken: -> true when answered.
static bool _sources_of(git::context_t context, git::repository_t repository, git::ignore_sources_t *sources)
{
    git::request_t asked = git::ignore_sources(context, repository);
    return git::wait(context, asked, 30.0) && git::take(context, asked, sources);
}

// **The ignore sources are one chain** (the second read's d.1): a repository's info/exclude of 4,096
// program rules and a core.excludesFile of one more. In git's order, the exclude is followed and the excludes file - which
// would take the chain past IGNORE_MAXIMUM_PROGRAMS - is not, so no walk's chain starts past the bound.
static void test_ignore_sources_chain(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("sources-chain", root, sizeof(root)));
    char path[PATH_MAX];
    _join(path, sizeof(path), root, ".git/info");
    filesystem::make_directory(path);
    _join(path, sizeof(path), root, ".git/info/exclude");
    size_t capacity = (size_t)4096 * 72 + 64;
    char *text = (char *)allocate(g_allocator, capacity);
    size_t at = 0;
    for (uint32_t program = 0; program < 4096; program++)
    {
        for (uint32_t token = 0; token < 16; token++)
        {
            at += (size_t)snprintf(text + at, capacity - at, "[a%c]", (program >> token) & 1 ? 'c' : 'b');
        }
        text[at++] = '\n';
    }
    CHECK(filesystem::write(path, text, at));
    free(g_allocator, text, capacity);
    char excludes[PATH_MAX];
    _join(excludes, sizeof(excludes), g_scratch, "sources-chain-excludes");
    CHECK(filesystem::write_text(excludes, "[xy]z\n"));
    const char *configure[] = {"config", "core.excludesFile", excludes};
    CHECK(_git(root, configure, PYCO_COUNT_OF(configure)) == 0);
    git::repository_t repository = git::open(context, root);
    git::ignore_sources_t sources = {};
    CHECK(_sources_of(context, repository, &sources));
    CHECK(!sources.exclude.too_large && sources.exclude.programs == 4096 && sources.exclude.program_tokens == 65536);
    CHECK(sources.excludes_file.too_large && sources.excludes_file.programs == 0 && sources.excludes_file.rule_count == 0);
    git::close(&sources);
    git::close(context, repository);
}

static int _compare_paths(const void *first, const void *second) { return strcmp(*(const char *const *)first, *(const char *const *)second); }

// A list `_git_lines` joined - each line ended by '|' - sorted in place: `ls-files --cached --others` lists the
// untracked files first, then the index's, so a list asked of as a set is sorted before it is compared.
static void _sort_lines(char *joined)
{
    char *lines[64] = {};
    uint32_t count = 0;
    for (char *at = joined; *at && count < 64;)
    {
        char *end = strchr(at, '|');
        if (!end)
        {
            break;
        }
        *end = 0;
        lines[count++] = at;
        at = end + 1;
    }
    qsort(lines, count, sizeof(char *), _compare_paths);
    char sorted[1024];
    size_t at = 0;
    sorted[0] = 0;
    for (uint32_t index = 0; index < count; index++)
    {
        at += (size_t)snprintf(sorted + at, sizeof(sorted) - at, "%s|", lines[index]);
    }
    memcpy(joined, sorted, at + 1);
}

// The files a walk of `root` keeps - its per-directory .gitignore files and the two sources, matched with `ignore_case`
// - sorted and joined by '|', as `_sort_lines` leaves git's.
static void _walked(const char *root, const git::ignore_sources_t &sources, bool ignore_case, char *out, size_t capacity)
{
    const filesystem::ignore_rules_t *extras[2] = {};
    uint32_t extra_count = git::list_ignore_extras(sources, extras);
    filesystem::walk_description_t description = {};
    description.root = root;
    description.rule_files = ".gitignore";
    description.extras = extras;
    description.extra_count = extra_count;
    description.rule_options.case_insensitive = ignore_case;
    description.skip_names = ".git";
    description.boundary_names = ".git";
    filesystem::walk_t walk = {};
    char *paths[64] = {};
    uint32_t count = 0;
    filesystem::walk_entry_t entry = {};
    if (filesystem::open(g_allocator, description, &walk))
    {
        while (filesystem::next(&walk, &entry) == filesystem::walk_state_t::entry)
        {
            if (entry.kind == filesystem::path_kind_t::file && count < 64)
            {
                paths[count] = allocate_array<char>(g_allocator, (size_t)entry.path.length + 1);
                memcpy(paths[count], entry.path.data, entry.path.length);
                paths[count][entry.path.length] = 0;
                count++;
            }
        }
        filesystem::close(&walk);
    }
    qsort(paths, count, sizeof(char *), _compare_paths);
    size_t at = 0;
    out[0] = 0;
    for (uint32_t index = 0; index < count; index++)
    {
        at += (size_t)snprintf(out + at, capacity - at, "%s|", paths[index]);
        free(g_allocator, paths[index], strlen(paths[index]) + 1);
    }
}

// **git's two ignore sources, read as git reads them**: info/exclude over core.excludesFile - its default from
// XDG_CONFIG_HOME - with a walk given them agreeing with `git ls-files --exclude-standard`; core.ignoreCase carried,
// a walk given it agreeing with git and one given false not (shown to differ); a configured value with `~`, its origin
// the repository's config; a relative value at the root; a link followed; a missing file empty; a sparse file of
// IGNORE_MAXIMUM_BYTES refused from its size; a linked worktree's exclude the common one; the parse on a worker.
// ---- a refused room told from every other failure ----

// How one ask of a door, and its take, came out.
enum class _asked_t : uint32_t
{
    whole = 0, // answered, and the answer the repository's
    refused,   // invalid, or taken false, with `*refused` set
    failed,    // anything else: no git, a wrong answer, a crash's kin - never the answer to a refused room
};

struct _ask_t
{
    git::context_t context;
    git::repository_t repository;
    const char *root;
    string_t blob;   // file.txt's object name at HEAD
    string_t commit; // HEAD's: an answer from any other repository - git run where nobody asked - is told by it
};

static _asked_t _taken(bool taken, bool whole, bool refused) { return taken ? (whole ? _asked_t::whole : _asked_t::failed) : (refused ? _asked_t::refused : _asked_t::failed); }

static _asked_t _ask_open(const _ask_t &ask)
{
    bool refused = false;
    git::repository_t repository = git::open(ask.context, ask.root, nullptr, &refused);
    bool whole = git::is_valid(ask.context, repository) && _same(git::root(ask.context, repository), ask.root);
    git::close(ask.context, repository);
    return _taken(handle_is_valid(repository.handle), whole, refused);
}

static _asked_t _ask_status(const _ask_t &ask)
{
    bool refused = false;
    git::request_t asked = git::status(ask.context, ask.repository, {}, git::untracked_t::all, &refused);
    if (!handle_is_valid(asked.handle))
    {
        return refused ? _asked_t::refused : _asked_t::failed;
    }
    git::wait(ask.context, asked, 30.0);
    git::status_t status = {};
    bool taken = git::take(ask.context, asked, &status, &refused);
    // Two entries, file.txt changed and new.txt untracked: a refused room for them is one the answer has to have.
    bool whole = taken && status.commit.length == ask.commit.length && memcmp(status.commit.data, ask.commit.data, ask.commit.length) == 0 && _text_is(status.branch, "main") && status.entry_count == 2;
    git::close(&status);
    return _taken(taken, whole, refused);
}

static _asked_t _ask_blob(const _ask_t &ask)
{
    bool refused = false;
    git::request_t asked = git::blob(ask.context, ask.repository, ask.blob, {}, &refused);
    if (!handle_is_valid(asked.handle))
    {
        return refused ? _asked_t::refused : _asked_t::failed;
    }
    git::wait(ask.context, asked, 30.0);
    git::blob_t blob = {};
    bool taken = git::take(ask.context, asked, &blob, &refused);
    bool whole = taken && !blob.missing && _text_is(blob.bytes, "one\n");
    git::close(&blob);
    return _taken(taken, whole, refused);
}

static _asked_t _ask_ignore_sources(const _ask_t &ask)
{
    bool refused = false;
    git::request_t asked = git::ignore_sources(ask.context, ask.repository, &refused);
    if (!handle_is_valid(asked.handle))
    {
        return refused ? _asked_t::refused : _asked_t::failed;
    }
    git::wait(ask.context, asked, 30.0);
    git::ignore_sources_t sources = {};
    bool taken = git::take(ask.context, asked, &sources, &refused);
    bool whole = taken && sources.exclude_path.length > 0;
    git::close(&sources);
    return _taken(taken, whole, refused);
}

// The requests a context still holds: none once every ask is taken, so a refused one's slot let go is seen before
// destroy lets every slot go.
static uint32_t _requests_held(git::context_t context)
{
    git::git_context_t *state = git::_context(context);
    if (!state)
    {
        return 0;
    }
    lock(state->mutex);
    uint32_t held = state->requests.count;
    unlock(state->mutex);
    return held;
}

// **One door swept** over a context on a refusing allocator: each call it and its take make refused in turn - on the
// caller's thread, the process thread or git's own - each answered as refused (or whole, where what was refused was a
// hint the push after had again), nothing written through, no request left held, and the same ask made again with
// nothing refused whole. Once the context is destroyed the allocator has every block back.
static void _refusals_swept(const char *door, _asked_t (*ask_door)(const _ask_t &), const char *root, string_t blob, string_t commit)
{
    refusing_allocator_t state = {.backing = g_allocator};
    allocator_t refusing = refusing_allocator(&state);
    _ask_t ask = {git::create({.allocator = &refusing}), {}, root, blob, commit};
    ask.repository = git::open(ask.context, root);
    CHECK(git::is_valid(ask.context) && git::is_valid(ask.context, ask.repository));
    CHECK(ask_door(ask) == _asked_t::whole); // the reference, and the cat-file child started, nothing refused
    uint32_t refusals = 0;
    bool answered = true;
    bool again = true;
    bool whole = false;
    uint64_t first_unanswered = 0; // said, so a failure names the call
    for (uint64_t call = 1; call < 4096 && !whole; call++)
    {
        uint64_t before = state.refused;
        state.refuse_call = state.calls + call;
        _asked_t got = ask_door(ask);
        state.refuse_call = 0;
        if (state.refused == before)
        {
            answered = answered && got == _asked_t::whole;
            whole = true; // every call it makes refused once
            break;
        }
        refusals++;
        answered = answered && got != _asked_t::failed && _requests_held(ask.context) == 0;
        again = again && ask_door(ask) == _asked_t::whole;
        if ((!answered || !again) && !first_unanswered)
        {
            first_unanswered = call;
            printf("%s: first not answered at call %llu: %s, %u request(s) held, the next ask whole %d\n", door, (unsigned long long)call, got == _asked_t::failed ? "failed" : "answered", _requests_held(ask.context), again);
        }
    }
    git::close(ask.context, ask.repository);
    git::destroy(ask.context);
    printf("%s: %u room(s) refused in turn, each answered as refused or whole %d, the next ask whole %d, every room of its own %d; every block back %d\n", door, refusals, answered, again, whole, state.blocks == 0);
    CHECK(refusals > 1 && answered && again && whole && state.blocks == 0);
}

// create's own rooms: the program's copy, the pools, `git version`'s command and what it said - each refused in turn,
// each answered invalid with `*refused` set and never as no git; the next create whole; every block back.
static void _create_refusals_swept()
{
    refusing_allocator_t state = {.backing = g_allocator};
    allocator_t refusing = refusing_allocator(&state);
    uint32_t refusals = 0;
    bool answered = true;
    bool whole = false;
    for (uint64_t call = 1; call < 512 && !whole; call++)
    {
        state.refuse_call = state.calls + call;
        uint64_t before = state.refused;
        bool refused = false;
        git::context_t context = git::create({.allocator = &refusing}, &refused);
        state.refuse_call = 0;
        bool met = state.refused > before;
        if (git::is_valid(context))
        {
            whole = !met;
            git::destroy(context);
            continue;
        }
        refusals++;
        if (answered && !(met && refused))
        {
            printf("create: first not answered at call %llu: a refusal met %d, said refused %d (%s)\n", (unsigned long long)call, met, refused, error());
        }
        answered = answered && met && refused;
    }
    printf("create: %u room(s) refused in turn, each answered as refused %d, the try with nothing refused whole %d, every block back %d\n", refusals, answered, whole, state.blocks == 0);
    CHECK(refusals > 2 && answered && whole && state.blocks == 0);
}

static void test_refused_rooms()
{
    char root[PATH_MAX];
    CHECK(_repository("refused", root, sizeof(root)));
    char changed[PATH_MAX];
    char untracked[PATH_MAX];
    _join(changed, sizeof(changed), root, "file.txt");
    _join(untracked, sizeof(untracked), root, "new.txt");
    CHECK(filesystem::write_text(changed, "two\n") && filesystem::write_text(untracked, "new\n")); // status's two entries
    git::context_t context = git::create({.allocator = g_allocator});
    git::repository_t repository = git::open(context, root);
    git::request_t asked = git::entry(context, repository, string("HEAD"), string("file.txt"));
    git::entry_t entry = {};
    CHECK(git::wait(context, asked, 30.0) && git::take(context, asked, &entry) && entry.objects[0].length == 40);
    char name[65] = {};
    memcpy(name, entry.objects[0].data, minimum(entry.objects[0].length, 64u));
    git::close(&entry);
    asked = git::status(context, repository);
    git::status_t status = {};
    CHECK(git::wait(context, asked, 30.0) && git::take(context, asked, &status) && status.commit.length == 40 && status.entry_count == 2);
    char commit[65] = {};
    memcpy(commit, status.commit.data, minimum(status.commit.length, 64u));
    git::close(&status);
    git::close(context, repository);
    git::destroy(context);

    _create_refusals_swept();
    _refusals_swept("open", _ask_open, root, string(name), string(commit));
    _refusals_swept("status", _ask_status, root, string(name), string(commit));
    _refusals_swept("a blob as stored", _ask_blob, root, string(name), string(commit));
    _refusals_swept("ignore_sources", _ask_ignore_sources, root, string(name), string(commit));
}

static void test_ignore_sources(git::context_t context)
{
    char root[PATH_MAX];
    CHECK(_repository("ignore-sources", root, sizeof(root)));
    char path[PATH_MAX];
    const struct
    {
        const char *name;
        const char *text;
    } files[] = {{".gitignore", "*.tmp\n*.case\n"}, {"a.tmp", "a\n"}, {"keep.log", "k\n"}, {"other.log", "o\n"}, {"b.exc", "b\n"}, {"c.xdg", "c\n"}, {"plain.txt", "p\n"}, {"x.CASE", "x\n"}, {".git/info/exclude", "*.exc\n!keep.log\n"}};
    _join(path, sizeof(path), root, ".git/info");
    filesystem::make_directory(path);
    for (uint32_t index = 0; index < PYCO_COUNT_OF(files); index++)
    {
        _join(path, sizeof(path), root, files[index].name);
        CHECK(filesystem::write_text(path, files[index].text));
    }
    // git's default excludes file: XDG_CONFIG_HOME is the suite's own, set by _isolate
    char xdg_git[PATH_MAX];
    _join(xdg_git, sizeof(xdg_git), getenv("XDG_CONFIG_HOME"), "git");
    filesystem::make_directory(xdg_git);
    char global[PATH_MAX];
    _join(global, sizeof(global), xdg_git, "ignore");
    CHECK(filesystem::write_text(global, "*.log\n*.xdg\n"));
    char repository_case[16];
    const char *ask_case[] = {"config", "--bool", "--get", "core.ignorecase"};
    CHECK(_git(root, ask_case, PYCO_COUNT_OF(ask_case), repository_case, sizeof(repository_case)) == 0); // git init writes it here
    bool ignore_case = strcmp(repository_case, "true") == 0;

    git::repository_t repository = git::open(context, root);
    git::ignore_sources_t sources = {};
    CHECK(_sources_of(context, repository, &sources));
    char expected[PATH_MAX];
    _join(expected, sizeof(expected), root, ".git/info/exclude");
    CHECK(_text_is(sources.exclude_path, expected) && _text_is(sources.excludes_file_path, global) && sources.excludes_file_origin.length == 0);
    CHECK(sources.ignore_case == ignore_case && sources.exclude.rule_count == 2 && sources.excludes_file.rule_count == 2);
    // the oracle: what git lists against what a walk given the two sources keeps
    const char *listed[] = {"ls-files", "--cached", "--others", "--exclude-standard"};
    char said[1024];
    char walked[1024];
    CHECK(_git_lines(root, listed, PYCO_COUNT_OF(listed), said, sizeof(said)) == 0);
    _sort_lines(said);
    _walked(root, sources, sources.ignore_case, walked, sizeof(walked));
    CHECK(strcmp(said, walked) == 0 && strstr(walked, "keep.log|") && !strstr(walked, "other.log") && !strstr(walked, "b.exc") && !strstr(walked, "c.xdg"));
    // core.ignoreCase: the carried value agrees with git, and the other one does not - shown on .gitignore's
    // against x.CASE, so the case asks of a difference
    _walked(root, sources, !sources.ignore_case, walked, sizeof(walked));
    CHECK(strcmp(said, walked) != 0);
    git::close(&sources);

    // configured, with `~`: its origin the repository's own config; a relative value at the root; a link followed
    char home_ignore[PATH_MAX];
    _join(home_ignore, sizeof(home_ignore), getenv("HOME"), "mine");
    char real_ignore[PATH_MAX];
    _join(real_ignore, sizeof(real_ignore), g_scratch, "real-ignore");
    CHECK(filesystem::write_text(real_ignore, "*.mine\n") && symlink(real_ignore, home_ignore) == 0);
    const char *tilde[] = {"config", "core.excludesFile", "~/mine"};
    CHECK(_git(root, tilde, PYCO_COUNT_OF(tilde)) == 0 && _sources_of(context, repository, &sources));
    char origin[PATH_MAX];
    _join(origin, sizeof(origin), root, ".git/config");
    CHECK(_text_is(sources.excludes_file_path, home_ignore) && _text_is(sources.excludes_file_origin, origin) && sources.excludes_file.rule_count == 1); // through the link
    git::close(&sources);
    const char *relative[] = {"config", "core.excludesFile", "relative-ignore"};
    char rooted[PATH_MAX];
    _join(rooted, sizeof(rooted), root, "relative-ignore");
    CHECK(filesystem::write_text(rooted, "*.rel\n") && _git(root, relative, PYCO_COUNT_OF(relative)) == 0 && _sources_of(context, repository, &sources));
    CHECK(_text_is(sources.excludes_file_path, rooted) && sources.excludes_file.rule_count == 1);
    git::close(&sources);
    // missing: no rules; a sparse file of the bound: refused from its size, nothing read
    const char *missing[] = {"config", "core.excludesFile", "no-such-file"};
    CHECK(_git(root, missing, PYCO_COUNT_OF(missing)) == 0 && _sources_of(context, repository, &sources) && sources.excludes_file.rule_count == 0 && !sources.excludes_file.too_large);
    git::close(&sources);
    char large[PATH_MAX];
    _join(large, sizeof(large), g_scratch, "large-ignore");
    CHECK(filesystem::write_text(large, "") && truncate(large, (off_t)filesystem::IGNORE_MAXIMUM_BYTES) == 0);
    const char *too_large[] = {"config", "core.excludesFile", large};
    CHECK(_git(root, too_large, PYCO_COUNT_OF(too_large)) == 0 && _sources_of(context, repository, &sources) && sources.excludes_file.too_large && sources.excludes_file.rule_count == 0);
    git::close(&sources);
    filesystem::remove(large);
    const char *unset[] = {"config", "--unset", "core.excludesFile"};
    CHECK(_git(root, unset, PYCO_COUNT_OF(unset)) == 0);

    // a linked worktree's exclude is the common directory's
    const char *add[] = {"worktree", "add", "-q", "--detach", "../ignore-linked"};
    CHECK(_git(root, add, PYCO_COUNT_OF(add)) == 0);
    char linked[PATH_MAX];
    _join(path, sizeof(path), g_scratch, "ignore-linked");
    CHECK(realpath(path, linked) != nullptr);
    git::repository_t other = git::open(context, linked);
    CHECK(_sources_of(context, other, &sources) && _text_is(sources.exclude_path, expected));
    git::close(&sources);
    git::close(context, other);

    // parsed on a worker of the jobs context the description names
    jobs::context_t workers = jobs::create({.worker_count = 2, .name = "git-tests", .allocator = g_allocator});
    git::context_t parsing = git::create({.allocator = g_allocator, .jobs = workers});
    git::repository_t there = git::open(parsing, root);
    CHECK(_sources_of(parsing, there, &sources) && sources.exclude.rule_count == 2);
    git::close(&sources);
    git::destroy(parsing);
    jobs::destroy(workers);
    git::close(context, repository);
    filesystem::remove(global); // the suite's default excludes file, which every later status would read
    filesystem::remove(home_ignore);
}

// A job that polls a request with done() until it is answered, as a second thread of the app's would.
struct _poller_t
{
    git::context_t context;
    git::request_t request;
};

static void _poll_job(void *user_data, uint32_t worker_index)
{
    PYCO_UNUSED(worker_index);
    _poller_t *poller = (_poller_t *)user_data;
    float64_t until = now() + 60.0;
    while (!git::done(poller->context, poller->request) && now() < until)
    {
        thread_sleep(1);
    }
}

// **Two threads frame one cat-file**: a worker polls one blob while the main thread waits on another of the same
// repository - each frames whatever has come, under the context's lock. For the sanitizer's gate.
static void test_blob_threads(git::context_t context)
{
    char root[PATH_MAX];
    _join(root, sizeof(root), g_scratch, "blobs");
    char real[PATH_MAX];
    CHECK(realpath(root, real) != nullptr);
    git::repository_t repository = git::open(context, real);
    char text[96], big[96];
    CHECK(_object_of(real, "HEAD:file.txt", text, sizeof(text)) && _object_of(real, "HEAD:big.dat", big, sizeof(big)));
    jobs::context_t workers = jobs::create({.worker_count = 1, .name = "git-pollers", .allocator = g_allocator});
    for (uint32_t round = 0; round < 4; round++)
    {
        _poller_t poller = {context, git::blob(context, repository, string(big))};
        git::request_t mine = git::blob(context, repository, string(text));
        jobs::wait_group_t group = {};
        CHECK(jobs::run(workers, {_poll_job, &poller}, &group));
        git::blob_t blob = {};
        CHECK(git::wait(context, mine, 30.0) && git::take(context, mine, &blob) && _bytes_are(blob.bytes, "one\n", 4));
        git::close(&blob);
        jobs::wait(workers, &group);
        CHECK(git::take(context, poller.request, &blob) && _pattern_is(blob.bytes, _BIG_BYTES));
        git::close(&blob);
    }
    jobs::destroy(workers);
    git::close(context, repository);
}

// ---- ignore rules and the walk against git ----
// git's own answers, never its tables: rule files and paths from a grammar, asked of `check-ignore` and of the value;
// trees with several rule files, asked of `ls-files` and of the walk. **git in the C locale**: its literal compares
// fold Latin-1 bytes under a UTF-8 locale on macOS, which the value does not follow (pyco_base.h, ignore rules).
// **A directory is made on disk and asked bare**, never with a trailing '/': `check-ignore abc/` matches the rule
// against the string and disagrees with git's own walk.

// git with these arguments in `directory`, `input` on its input, its whole output into `output`. -> its exit code, -1
// when it could not be run.
static int32_t _git_whole(const char *directory, const char *const *arguments, uint32_t count, string_t input, list_t<char> *output)
{
    const char *argv[24] = {"git"};
    for (uint32_t index = 0; index < count && index + 1 < PYCO_COUNT_OF(argv); index++)
    {
        argv[index + 1] = arguments[index];
    }
    const char *const environment[] = {"LC_ALL=C"};
    process::spawn_description_t description = {};
    description.arguments = argv;
    description.argument_count = count + 1;
    description.environment = environment;
    description.environment_count = PYCO_COUNT_OF(environment);
    description.directory = directory;
    description.input = input.length ? process::stream_mode_t::pipe : process::stream_mode_t::null;
    description.output = process::stream_mode_t::pipe;
    description.input_bytes = input.length + 1;
    description.timeout = 120.0;
    process::process_t child = process::spawn(g_processes, description);
    if (!handle_is_valid(child.handle))
    {
        return -1;
    }
    if (input.length)
    {
        process::write(g_processes, child, input);
        process::close_input(g_processes, child);
    }
    list_clear(output);
    while (!process::at_end(g_processes, child, process::stream_t::output))
    {
        process::wait_output(g_processes, child, 1.0);
        char chunk[16384];
        for (uint32_t got = process::read(g_processes, child, process::stream_t::output, chunk, sizeof(chunk)); got; got = process::read(g_processes, child, process::stream_t::output, chunk, sizeof(chunk)))
        {
            for (uint32_t at = 0; at < got; at++)
            {
                list_push(output, chunk[at]);
            }
        }
    }
    process::exit_t ending = {};
    bool ended = process::wait(g_processes, child, 120.0, &ending);
    process::release(g_processes, child);
    return ended && !ending.signal ? ending.code : -1;
}

// The grammar the fuzz writes rule files and paths from: every form of git's language the value takes apart, in
// small enough an alphabet that paths and rules meet.
static const char *const IGNORE_PIECES[] = {"a", "b", "A", ".", "x", "-", "/", "*", "**", "***", "?", "[ab]", "[!a]", "[^b]", "[a-b]", "[b-a]", "[]a]", "[a-]",
                                            "[[:alpha:]]", "[[:upper:]]", "[[:lower:]]", "[[:digit:]]", "[[:punct:]]", "[[:bogus:]]", "[a", "\\", "\\*", "\\[", "\\ ",
                                            " ", "!", "#", ".o", "*.o", "\xc3\xa9", "[A-B]", "[[:space:]]", "[\\]]", "\\!", "\\#", "[/]", "\t", "**/", "/**", "/**/",
                                            "a/**/b", "\\/", "\\A", "[A]", "[[:upper:]x]"};
static const char *const IGNORE_NAME_BYTES[] = {"a", "b", "A", "B", ".", "x", "-", "]", "[", "!", "#", " ", "\\", "*", "?", "\xc3\xa9", "1"};
static const char *const IGNORE_LINE_ENDINGS[] = {"\n", "\r\n", "\r\r\n", "\t\n", " \t \n"};

// Whole components a rule is made of half the time: every class wildmatch knows and the negated sets, alone between
// separators, so a set meets whole names - digits, specials - and stands next to a '/'. A fuzz whose rules rarely held
// one alone let a [:punct:] that took digits pass twenty seeds unseen.
static const char *const IGNORE_WHOLE_COMPONENTS[] = {"[[:alnum:]]", "[[:alpha:]]", "[[:blank:]]", "[[:cntrl:]]", "[[:digit:]]", "[[:graph:]]", "[[:lower:]]", "[[:print:]]",
                                                      "[[:punct:]]", "[[:space:]]", "[[:upper:]]", "[[:xdigit:]]", "[!a]", "[^b]", "[!1]", "[^-]", "[!x]?", "?[^a]"};
// Whole names a path is made of a third of the time: digits alone, specials alone.
static const char *const IGNORE_WHOLE_NAMES[] = {"1", "12", "7", "-", "#", "!", "]", "--", "!1", "-7"};

static void _ignore_rule_text(random_t *random, list_t<char> *text)
{
    char rule[256] = "";
    if (random_float(random) < 0.5f)
    {
        uint32_t pieces = (uint32_t)random_range(random, 1, 5);
        for (uint32_t piece = 0; piece < pieces; piece++)
        {
            strncat(rule, IGNORE_PIECES[random_range(random, 0, PYCO_COUNT_OF(IGNORE_PIECES) - 1)], sizeof(rule) - strlen(rule) - 1);
        }
    }
    else
    {
        uint32_t components = (uint32_t)random_range(random, 1, 3);
        for (uint32_t component = 0; component < components; component++)
        {
            if (component)
            {
                strncat(rule, "/", sizeof(rule) - strlen(rule) - 1);
            }
            const char *whole = random_float(random) < 0.6f ? IGNORE_WHOLE_COMPONENTS[random_range(random, 0, PYCO_COUNT_OF(IGNORE_WHOLE_COMPONENTS) - 1)]
                                                            : IGNORE_PIECES[random_range(random, 0, PYCO_COUNT_OF(IGNORE_PIECES) - 1)];
            strncat(rule, whole, sizeof(rule) - strlen(rule) - 1);
        }
    }
    float32_t roll = random_float(random);
    const char *before = roll < 0.15f ? "!" : (roll < 0.25f ? "/" : "");
    const char *after = random_float(random) < 0.2f ? "/" : "";
    const char *spaces = random_float(random) < 0.1f ? "  " : "";
    char line[320];
    snprintf(line, sizeof(line), "%s%s%s%s", before, rule, after, spaces);
    if (random_float(random) < 0.15f)
    {
        const char *const extra[] = {"", "   ", "#comment", "\r", "\\", "\t"};
        snprintf(line, sizeof(line), "%s", extra[random_range(random, 0, PYCO_COUNT_OF(extra) - 1)]);
    }
    for (const char *at = line; *at; at++)
    {
        list_push(text, *at);
    }
    for (const char *at = IGNORE_LINE_ENDINGS[random_range(random, 0, PYCO_COUNT_OF(IGNORE_LINE_ENDINGS) - 1)]; *at; at++)
    {
        list_push(text, *at);
    }
}

// One seed: a rule file of `rule_count` lines and 300 paths, asked of git and of the value at both folds. A path's
// kind is the disk's, as git lstat's it - on a case-insensitive volume `x/A` is the directory made as `x/a`. -> the
// queries compared; the first differences printed, with the rule file, so the seed can be read by hand.
// The prefilter's account over an oracle run: the rule runs it spared, and the answers it moved (none, or a fault).
static uint64_t g_prefilter_skipped;
static uint32_t g_prefilter_moved;

static uint32_t _ignore_oracle_seed(uint32_t seed, uint32_t rule_count, bool fold, uint32_t *different)
{
    random_t random = {};
    random_seed(&random, seed);
    char root[PATH_MAX];
    char name[64];
    snprintf(name, sizeof(name), "ignore-%u-%s", seed, fold ? "folded" : "plain");
    _join(root, sizeof(root), g_scratch, name);
    filesystem::remove_recursive(root);
    const char *init[] = {"init", "-q", "--template=", root};
    list_t<char> output = {};
    list_init(&output, g_allocator);
    if (_git_whole(g_scratch, init, PYCO_COUNT_OF(init), {}, &output) != 0)
    {
        list_free(&output);
        return 0;
    }
    list_t<char> rules = {};
    list_init(&rules, g_allocator);
    if (random_float(&random) < 0.2f)
    {
        for (const char *at = "\xef\xbb\xbf"; *at; at++)
        {
            list_push(&rules, *at);
        }
    }
    for (uint32_t rule = 0; rule < rule_count; rule++)
    {
        _ignore_rule_text(&random, &rules);
    }
    if (random_float(&random) < 0.3f)
    {
        while (rules.length && rules.data[rules.length - 1] == '\n')
        {
            rules.length--; // a last line with no newline
        }
    }
    char rule_path[PATH_MAX];
    _join(rule_path, sizeof(rule_path), root, ".gitignore");
    filesystem::write(rule_path, rules.data, rules.length);

    // The paths: one to four components; a parent of another, or one in four, made a directory on disk.
    list_t<char *> paths = {};
    list_init(&paths, g_allocator);
    for (uint32_t index = 0; index < 300; index++)
    {
        char path[256] = "";
        uint32_t components = (uint32_t)random_range(&random, 1, 4);
        for (uint32_t component = 0; component < components; component++)
        {
            char part[32] = "";
            if (random_float(&random) < 0.33f)
            {
                strcpy(part, IGNORE_WHOLE_NAMES[random_range(&random, 0, PYCO_COUNT_OF(IGNORE_WHOLE_NAMES) - 1)]);
            }
            else
            {
                uint32_t bytes = (uint32_t)random_range(&random, 1, 3);
                for (uint32_t byte = 0; byte < bytes; byte++)
                {
                    strcat(part, IGNORE_NAME_BYTES[random_range(&random, 0, PYCO_COUNT_OF(IGNORE_NAME_BYTES) - 1)]);
                }
            }
            if (strcmp(part, ".") == 0 || strcmp(part, "..") == 0)
            {
                strcpy(part, "x");
            }
            if (component)
            {
                strcat(path, "/");
            }
            strcat(path, part);
        }
        bool directory = random_float(&random) < 0.25f;
        char full[PATH_MAX];
        _join(full, sizeof(full), root, path);
        if (directory)
        {
            filesystem::make_directory(full);
        }
        else
        {
            char parent[PATH_MAX];
            snprintf(parent, sizeof(parent), "%s", full);
            char *slash = strrchr(parent, '/');
            *slash = 0;
            filesystem::make_directory(parent);
        }
        list_push(&paths, string_duplicate(g_allocator, path));
    }
    list_t<char> queries = {};
    list_init(&queries, g_allocator);
    for (uint32_t index = 0; index < paths.length; index++)
    {
        for (const char *at = paths.data[index]; *at; at++)
        {
            list_push(&queries, *at);
        }
        list_push(&queries, '\0');
    }
    const char *ask[] = {"-c", fold ? "core.ignorecase=true" : "core.ignorecase=false", "check-ignore", "--no-index", "-z", "-v", "-n", "--stdin"};
    int32_t asked = _git_whole(root, ask, PYCO_COUNT_OF(ask), {queries.data, queries.length}, &output);

    filesystem::ignore_options_t options = {};
    options.case_insensitive = fold;
    filesystem::ignore_rules_t parsed = {};
    filesystem::parse(g_allocator, rules.data, rules.length, string(""), string(".gitignore"), &parsed, options);
    const filesystem::ignore_rules_t *files[] = {&parsed};
    uint32_t compared = 0;
    const char *at = output.data;
    const char *end = output.data + output.length;
    // check-ignore -z -v -n: four fields an answer - source, line, rule, path - the first three empty with no rule.
    for (uint32_t index = 0; asked == 0 && index < paths.length && at < end; index++)
    {
        const char *fields[4] = {};
        for (uint32_t field = 0; field < 4 && at < end; field++)
        {
            fields[field] = at;
            at += strlen(at) + 1;
        }
        if (!fields[3] || strcmp(fields[3], paths.data[index]) != 0)
        {
            (*different)++;
            printf("  ignore oracle seed %u: answers out of step at %s\n", seed, paths.data[index]);
            break;
        }
        char full[PATH_MAX];
        _join(full, sizeof(full), root, paths.data[index]);
        filesystem::path_info_t path_info = {};
        bool is_directory = filesystem::info(full, &path_info) && path_info.kind == filesystem::path_kind_t::directory;
        filesystem::ignore_match_t found = filesystem::match(files, 1, string(paths.data[index]), is_directory);
        // The prefilter moves no answer: one rule file asked with it and with every rule asked, as
        // before it, decides by the same rule.
        filesystem::ignore_match_t prefiltered = filesystem::match(&parsed, string(paths.data[index]), is_directory);
        filesystem::ignore_match_t unfiltered = filesystem::_match_unfiltered(&parsed, string(paths.data[index]), is_directory);
        if (prefiltered.verdict != unfiltered.verdict || prefiltered.rule != unfiltered.rule)
        {
            (*different)++;
            if (g_prefilter_moved++ < 6)
            {
                printf("  ignore oracle seed %u%s: %s - the prefilter moved the answer: rule %u, every rule asked: rule %u\n", seed, fold ? " (folded)" : "", paths.data[index], prefiltered.rule, unfiltered.rule);
            }
        }
        g_prefilter_skipped += filesystem::_ignore_rules_asked(&parsed, string(paths.data[index]), is_directory, false) - filesystem::_ignore_rules_asked(&parsed, string(paths.data[index]), is_directory, true);
        char line[16] = "";
        const char *rule_text = "";
        uint32_t rule_length = 0;
        if (found.verdict != filesystem::ignore_verdict_t::none)
        {
            snprintf(line, sizeof(line), "%u", found.file->rules[found.rule].line);
            rule_text = found.file->rules[found.rule].text.data;
            rule_length = found.file->rules[found.rule].text.length;
        }
        bool same = strcmp(fields[1], line) == 0 && strlen(fields[2]) == rule_length && memcmp(fields[2], rule_text, rule_length) == 0;
        compared++;
        if (!same)
        {
            if ((*different)++ < 6)
            {
                printf("  ignore oracle seed %u%s: %s%s - git: line %s rule \"%s\"; ours: line %s rule \"%.*s\"\n", seed, fold ? " (folded)" : "", paths.data[index], is_directory ? " (directory)" : "", fields[1], fields[2], line, (int)rule_length, rule_text);
            }
        }
    }
    if (*different)
    {
        // The rule file's own bytes into the log, escaped, so the seed can be read without running it again: the
        // suite's scratch directory goes when it ends.
        printf("  ignore oracle seed %u: its rule file (%s):\n    \"", seed, fold ? "folded" : "plain");
        for (uint32_t index = 0; index < rules.length; index++)
        {
            uint8_t byte = (uint8_t)rules.data[index];
            if (byte == '\n')
            {
                printf("\\n\"\n    \"");
            }
            else if (byte < 0x20 || byte >= 0x7f || byte == '"' || byte == '\\')
            {
                printf("\\x%02x", byte);
            }
            else
            {
                putchar(byte);
            }
        }
        printf("\"\n");
    }
    filesystem::remove_recursive(root);
    filesystem::free(&parsed);
    for (uint32_t index = 0; index < paths.length; index++)
    {
        pyco::free(g_allocator, paths.data[index], strlen(paths.data[index]) + 1);
    }
    list_free(&paths);
    list_free(&queries);
    list_free(&rules);
    list_free(&output);
    return compared;
}

// Seeds against git, both folds; with `report` the count of queries. A long run is tests/git/ignore_fuzz.cmake's.
static void test_ignore_oracle(uint32_t first_seed, uint32_t seeds, bool report)
{
    uint32_t compared = 0;
    uint32_t different = 0;
    g_prefilter_skipped = 0;
    g_prefilter_moved = 0;
    for (uint32_t seed = first_seed; seed < first_seed + seeds && different == 0; seed++)
    {
        uint32_t rules = 6 + (seed % 5) * 6; // six to thirty lines
        compared += _ignore_oracle_seed(seed, rules, false, &different);
        compared += different ? 0 : _ignore_oracle_seed(seed, rules, true, &different);
    }
    CHECK(different == 0 && compared > seeds * 400);
    // The prefilter spared runs: "no answer moved" is said of a prefilter that filtered.
    CHECK(g_prefilter_moved == 0 && g_prefilter_skipped > 0);
    if (report || different)
    {
        printf("ignore oracle: seeds %u..%u, %u queries asked of git and of the value, %u different; the prefilter spared %llu rule runs and moved %u answers\n", first_seed, first_seed + seeds - 1, compared, different, (unsigned long long)g_prefilter_skipped, g_prefilter_moved);
    }
}

// git's own walk against ours: trees with a rule file in several directories, info/exclude and core.excludesFile as
// the caller's sources, `.git` skipped and a nested repository a boundary. What `ls-files -o` lists is what the walk
// hands back not ignored, and every file `ls-files -o -i` lists is one the walk calls ignored or lies under a
// directory it does - which it never enters. Names are git's (composed): the entry's composed form where it has one.
static void test_ignore_walk_oracle()
{
    struct tree_t
    {
        const char *name;
        const char *entries[16];
    };
    const tree_t trees[] = {
        {"walk-one", {".gitignore=*.log\nbuild/\n!keep.log\n", "a.txt", "x.log", "keep.log", "build/out.o", "src/.gitignore=*.c\n!main.c\n", "src/main.c", "src/other.c", "src/inner/helper.c", "src/inner/notes.txt", "docs/readme.md"}},
        {"walk-two", {".gitignore=/top\n*.tmp\n", "top", "a/top", "a/.gitignore=!*.tmp\nd/e\n", "a/b.tmp", "a/d/e", "d/e", "c.tmp", "abc/x", "abc/keep", "abc/.gitignore=*\n!keep\n"}},
        {"walk-nested", {".gitignore=*.log\n", "top.log", "plain.txt", "nested/.gitignore=*.txt\n", "nested/a.log", "nested/b.txt"}},
        {"walk-names", {".gitignore=caf\xc3\xa9\n", "cafe\xcc\x81", "caf\xc3\xa9s/x", "other"}},
    };
    // The caller's own sources: info/exclude in every repository, core.excludesFile from the isolated XDG directory.
    char excludes_file[PATH_MAX];
    _join(excludes_file, sizeof(excludes_file), g_scratch, "config/git/ignore");
    char excludes_directory[PATH_MAX];
    _join(excludes_directory, sizeof(excludes_directory), g_scratch, "config/git");
    filesystem::make_directory(excludes_directory);
    const char global_text[] = "*.md\n!plain.txt\n";
    const char exclude_text[] = "other\nplain.txt\n";
    filesystem::write(excludes_file, global_text, strlen(global_text));
    filesystem::ignore_rules_t exclude = {};
    filesystem::ignore_rules_t global = {};
    filesystem::parse(g_allocator, exclude_text, strlen(exclude_text), string(""), string("info/exclude"), &exclude);
    filesystem::parse(g_allocator, global_text, strlen(global_text), string(""), string("ignore"), &global);
    const filesystem::ignore_rules_t *extras[] = {&exclude, &global};
    list_t<char> output = {};
    list_init(&output, g_allocator);
    for (uint32_t tree = 0; tree < PYCO_COUNT_OF(trees); tree++)
    {
        char root[PATH_MAX];
        _join(root, sizeof(root), g_scratch, trees[tree].name);
        filesystem::remove_recursive(root);
        const char *init[] = {"init", "-q", "--template=", root};
        CHECK(_git_whole(g_scratch, init, PYCO_COUNT_OF(init), {}, &output) == 0);
        char info_directory[PATH_MAX];
        _join(info_directory, sizeof(info_directory), root, ".git/info");
        filesystem::make_directory(info_directory);
        char info_exclude[PATH_MAX];
        _join(info_exclude, sizeof(info_exclude), info_directory, "exclude");
        filesystem::write(info_exclude, exclude_text, strlen(exclude_text));
        for (uint32_t entry = 0; entry < PYCO_COUNT_OF(trees[tree].entries) && trees[tree].entries[entry]; entry++)
        {
            const char *text = trees[tree].entries[entry];
            const char *equals_sign = strchr(text, '=');
            char relative[256];
            snprintf(relative, sizeof(relative), "%.*s", (int)(equals_sign ? equals_sign - text : (ptrdiff_t)strlen(text)), text);
            char full[PATH_MAX];
            _join(full, sizeof(full), root, relative);
            char parent[PATH_MAX];
            snprintf(parent, sizeof(parent), "%s", full);
            *strrchr(parent, '/') = 0;
            filesystem::make_directory(parent);
            const char *content = equals_sign ? equals_sign + 1 : "";
            filesystem::write(full, content, strlen(content));
        }
        if (strcmp(trees[tree].name, "walk-nested") == 0)
        {
            char nested[PATH_MAX];
            _join(nested, sizeof(nested), root, "nested");
            const char *nested_init[] = {"init", "-q", "--template=", nested};
            CHECK(_git_whole(root, nested_init, PYCO_COUNT_OF(nested_init), {}, &output) == 0);
        }

        // git: what its walk lists not ignored, and what it lists ignored.
        const char *others[] = {"ls-files", "-o", "--exclude-standard", "-z"};
        const char *ignored[] = {"ls-files", "-o", "-i", "--exclude-standard", "-z"};
        CHECK(_git_whole(root, others, PYCO_COUNT_OF(others), {}, &output) == 0);
        list_t<char *> git_others = {};
        list_init(&git_others, g_allocator);
        for (const char *at = output.data; at < output.data + output.length; at += strlen(at) + 1)
        {
            list_push(&git_others, string_duplicate(g_allocator, at));
        }
        CHECK(_git_whole(root, ignored, PYCO_COUNT_OF(ignored), {}, &output) == 0);
        list_t<char *> git_ignored = {};
        list_init(&git_ignored, g_allocator);
        for (const char *at = output.data; at < output.data + output.length; at += strlen(at) + 1)
        {
            list_push(&git_ignored, string_duplicate(g_allocator, at));
        }

        // Ours.
        filesystem::walk_t walk = {};
        filesystem::walk_entry_t entry = {};
        list_t<char *> ours_others = {};
        list_t<char *> ours_ignored = {}; // ignored files, and ignored directories with a '/'
        list_init(&ours_others, g_allocator);
        list_init(&ours_ignored, g_allocator);
        CHECK(filesystem::open(g_allocator, {.root = root, .rule_files = ".gitignore", .extras = extras, .extra_count = 2, .skip_names = ".git", .boundary_names = ".git", .report_ignored = true}, &walk));
        while (filesystem::next(&walk, &entry) == filesystem::walk_state_t::entry)
        {
            string_t name = entry.composed.length ? entry.composed : entry.path;
            char named[512];
            bool directory = entry.kind == filesystem::path_kind_t::directory;
            snprintf(named, sizeof(named), "%.*s%s", (int)name.length, name.data, directory ? "/" : "");
            if (entry.ignore.verdict == filesystem::ignore_verdict_t::ignored)
            {
                list_push(&ours_ignored, string_duplicate(g_allocator, named));
            }
            else if (!directory || entry.boundary)
            {
                list_push(&ours_others, string_duplicate(g_allocator, named)); // a boundary is listed as `nested/`, as git does
            }
        }
        filesystem::close(&walk);

        // Not ignored: the same set.
        uint32_t missing = 0;
        for (uint32_t index = 0; index < git_others.length; index++)
        {
            bool found = false;
            for (uint32_t ours = 0; ours < ours_others.length && !found; ours++)
            {
                found = strcmp(git_others.data[index], ours_others.data[ours]) == 0;
            }
            if (!found)
            {
                printf("  walk oracle %s: git lists %s, the walk does not\n", trees[tree].name, git_others.data[index]);
                missing++;
            }
        }
        CHECK(missing == 0 && git_others.length == ours_others.length);
        // Ignored: each of git's is one of ours, or under an ignored directory of ours.
        uint32_t unexplained = 0;
        for (uint32_t index = 0; index < git_ignored.length; index++)
        {
            bool explained = false;
            for (uint32_t ours = 0; ours < ours_ignored.length && !explained; ours++)
            {
                const char *mine = ours_ignored.data[ours];
                size_t length = strlen(mine);
                explained = strcmp(git_ignored.data[index], mine) == 0 || (mine[length - 1] == '/' && strncmp(git_ignored.data[index], mine, length) == 0);
            }
            if (!explained)
            {
                printf("  walk oracle %s: git ignores %s, the walk does not\n", trees[tree].name, git_ignored.data[index]);
                unexplained++;
            }
        }
        CHECK(unexplained == 0);
        list_t<char *> *lists[] = {&git_others, &git_ignored, &ours_others, &ours_ignored};
        for (uint32_t list = 0; list < PYCO_COUNT_OF(lists); list++)
        {
            for (uint32_t index = 0; index < lists[list]->length; index++)
            {
                pyco::free(g_allocator, lists[list]->data[index], strlen(lists[list]->data[index]) + 1);
            }
            list_free(lists[list]);
        }
        filesystem::remove_recursive(root);
    }
    filesystem::remove(excludes_file);
    filesystem::free(&exclude);
    filesystem::free(&global);
    list_free(&output);
}

// An unborn repository at <scratch>/<name> in `format`, its one file staged and no commit; its real path into `path`.
static bool _unborn(const char *name, const char *format, char *path, size_t capacity)
{
    char made[PATH_MAX];
    _join(made, sizeof(made), g_scratch, name);
    char object_format[32];
    snprintf(object_format, sizeof(object_format), "--object-format=%s", format);
    const char *init[] = {"init", "-q", "-b", "main", "--template=", object_format, made};
    char file[PATH_MAX];
    _join(file, sizeof(file), made, "file.txt");
    const char *add[] = {"add", "file.txt"};
    return _git(g_scratch, init, PYCO_COUNT_OF(init)) == 0 && filesystem::write_text(file, "one\n") && _git(made, add, PYCO_COUNT_OF(add)) == 0 && realpath(made, path) && strlen(path) < capacity;
}

// **HEAD before the first commit is no failure**: in a repository just made, with a file staged, each of the
// four asked at HEAD answers - an entry missing, a log empty, a blame missing (with contents and without), changes every
// staged file added (to the index, kept to a path, and to a tree) - and nothing is logged; at SHA-256 the empty tree is
// that format's. A name that does not exist still fails in git's words - a misspelt HEAD, the unborn branch's own name, an
// object name the repository has not - as does a born repository's blame of a path not in HEAD, its own words kept, and a
// detached HEAD at nothing, a broken repository rather than a fresh one. The index is index_entry's, and entry refuses
// an empty revision.
static void test_unborn_head(git::context_t context)
{
    char real[PATH_MAX];
    CHECK(_unborn("unborn", "sha1", real, sizeof(real)));
    git::repository_t repository = git::open(context, real);
    CHECK(git::is_valid(context, repository));
    uint32_t logged = 0;
    CHECK(log_add_sink({_count_errors, &logged}));
    git::entry_t entry = {};
    CHECK(_entry_of(context, repository, string("HEAD"), string("file.txt"), &entry) && entry.missing);
    git::close(&entry);
    char subjects[4][64] = {};
    CHECK(_log_of(context, repository, subjects, 4) == 0);
    git::blame_t blame = {};
    CHECK(_blame_of(context, repository, "file.txt", &blame) && blame.missing && blame.range_count == 0);
    git::close(&blame);
    CHECK(_blame_of(context, repository, "file.txt", &blame, {}, string("one\ntwo\n")) && blame.missing);
    git::close(&blame);
    git::changes_t changes = {};
    CHECK(_changes_of(context, repository, string("HEAD"), {}, &changes) && changes.entry_count == 1 && _change_at(changes, "file.txt") && _change_at(changes, "file.txt")->change == git::change_t::added &&
          _change_at(changes, "file.txt")->objects[1].length == 40);
    git::close(&changes);
    CHECK(_changes_of(context, repository, string("HEAD"), {}, &changes, string("file.txt")) && changes.entry_count == 1);
    git::close(&changes);
    char tree[96] = {};
    const char *write_tree[] = {"write-tree"};
    CHECK(_git(real, write_tree, PYCO_COUNT_OF(write_tree), tree, sizeof(tree)) == 0);
    tree[strcspn(tree, "\n")] = 0;
    CHECK(_changes_of(context, repository, string("HEAD"), string(tree), &changes) && changes.entry_count == 1 && _change_at(changes, "file.txt"));
    git::close(&changes);
    CHECK(logged == 0); // answers, every one: nothing logged
    log_remove_sink(&logged);

    // a name that does not exist fails, in git's words: a misspelt HEAD, the unborn branch's own name, an object name
    log_set_console(false);
    CHECK(!_entry_of(context, repository, string("HEDA"), string("file.txt"), &entry) && strstr(error(), "HEDA"));
    CHECK(!_entry_of(context, repository, string("main"), string("file.txt"), &entry) && strstr(error(), "main"));
    CHECK(!_changes_of(context, repository, string("HEDA"), {}, &changes) && strstr(error(), "HEDA"));
    static const char ABSENT[] = "0123456789abcdef0123456789abcdef01234567";
    CHECK(_log_of(context, repository, subjects, 4, string(ABSENT)) == UINT32_MAX);
    CHECK(!_blame_of(context, repository, "file.txt", &blame, string(ABSENT)) && error()[0]);
    log_set_console(true);

    // the index is index_entry's; entry refuses no revision, a status's empty commit never the index by accident
    CHECK(_entry_of(context, repository, {}, string("file.txt"), &entry) && !entry.missing && entry.objects[0].length == 40);
    git::close(&entry);
    CHECK(!handle_is_valid(git::entry(context, repository, {}, string("file.txt")).handle) && strstr(error(), "index_entry"));
    git::close(context, repository);

    // a born repository's blame of a path not in HEAD: followed up, and its own words given back
    char born[PATH_MAX];
    CHECK(_repository("unborn-born", born, sizeof(born)));
    git::repository_t made = git::open(context, born);
    log_set_console(false);
    CHECK(!_blame_of(context, made, "nothere.txt", &blame) && strstr(error(), "nothere.txt"));
    log_set_console(true);
    git::close(context, made);

    // a detached HEAD at nothing: a broken repository, not a fresh one - its failure, not an empty answer
    char broken[PATH_MAX];
    CHECK(_unborn("unborn-detached", "sha1", broken, sizeof(broken)));
    char head[PATH_MAX];
    _join(head, sizeof(head), broken, ".git/HEAD");
    CHECK(filesystem::write_text(head, "1234567890123456789012345678901234567890\n"));
    git::repository_t detached = git::open(context, broken);
    log_set_console(false);
    CHECK(git::is_valid(context, detached) && !_entry_of(context, detached, string("HEAD"), string("file.txt"), &entry) && error()[0]);
    log_set_console(true);
    git::close(context, detached);

    // SHA-256: the empty tree that format's, the added file at 64 hex digits
    char wide[PATH_MAX];
    if (_unborn("unborn-sha256", "sha256", wide, sizeof(wide)))
    {
        git::repository_t sha256 = git::open(context, wide);
        CHECK(_changes_of(context, sha256, string("HEAD"), {}, &changes) && changes.entry_count == 1 && _change_at(changes, "file.txt") && _change_at(changes, "file.txt")->objects[1].length == 64);
        git::close(&changes);
        git::close(context, sha256);
    }
    else
    {
        printf("unborn_head: this git makes no SHA-256 repository - its leg not run\n");
    }
}

// **Words a terminal shows as text alone**: no C0 control, no 0x7f, and every byte from 0x80 up part of
// a well-formed UTF-8 sequence that is no C1 control (U+0080-U+009F). The test's own reading, apart from the library's.
static bool _words_clean(const char *words)
{
    const uint8_t *at = (const uint8_t *)words;
    while (*at)
    {
        uint8_t lead = *at;
        uint32_t length = lead < 0x80 ? 1 : lead >= 0xc2 && lead <= 0xdf ? 2
                                        : lead >= 0xe0 && lead <= 0xef   ? 3
                                        : lead >= 0xf0 && lead <= 0xf4   ? 4
                                                                         : 0;
        if (length == 0 || lead < 0x20 || lead == 0x7f || (lead == 0xc2 && at[1] < 0xa0))
        {
            return false;
        }
        for (uint32_t index = 1; index < length; index++)
        {
            if (at[index] < 0x80 || at[index] > 0xbf)
            {
                return false;
            }
        }
        at += length;
    }
    return true;
}

// A block of exactly `text`'s bytes and nothing after them, from malloc itself: the sanitizers' build sees a read
// past its last byte.
static char *_exact(const char *text, size_t length)
{
    char *block = (char *)::malloc(length);
    memcpy(block, text, length);
    return block;
}

// **A failure's words quote git's bytes by their length**: blame's malformed header and tag lines as the
// last of an output with nothing after it, cat-file's bytes nobody asked for at a run's end, a header too long whose
// holder still has an earlier header's bytes, a ref line quoted to its own end; a mode's digits refused by their count
// before any is multiplied; an octal `\000` refused in a quoted path. And a record's control bytes escaped, never raw.
static void test_quoted_rules()
{
    using namespace git;
    char words[256];

    // blame: a header that is not one, then a tag that is not one, each the last bytes git sent
    const char header_text[] = "zz 1 1 1\n";
    char *exact = _exact(header_text, sizeof(header_text) - 1);
    _blame_reader_t reader = {};
    _blame_reader_init(&reader, g_allocator, 40);
    CHECK(!_blame_read(&reader, exact, (uint32_t)sizeof(header_text) - 1, words, sizeof(words)) && strstr(words, "\"zz 1 1 1\""));
    _blame_reader_free(&reader);
    ::free(exact);
    const char tag_text[] = H40 " 1 1 1\nprevious zz\n";
    exact = _exact(tag_text, sizeof(tag_text) - 1);
    reader = {};
    _blame_reader_init(&reader, g_allocator, 40);
    CHECK(!_blame_read(&reader, exact, (uint32_t)sizeof(tag_text) - 1, words, sizeof(words)) && strstr(words, "\"previous zz\""));
    _blame_reader_free(&reader);
    ::free(exact);

    // cat-file: bytes with no ask outstanding, the run's whole length
    _repository_slot_t repository = {};
    uint64_t size = 0;
    const char unasked[] = "unasked";
    exact = _exact(unasked, sizeof(unasked) - 1);
    CHECK(_frame(nullptr, &repository, exact, (uint32_t)sizeof(unasked) - 1, &size, words, sizeof(words)) == _framed_t::lost && strstr(words, "\"unasked\""));
    ::free(exact);
    // ... a header past its holder, an earlier header's bytes still in it: they are no part of this one
    repository.batch.count = 1;
    repository.batch.frame = _frame_t::header;
    memset(repository.batch.header, 'S', sizeof(repository.batch.header));
    repository.batch.header_length = 0;
    char overlong[200];
    memset(overlong, 'h', sizeof(overlong));
    CHECK(_frame(nullptr, &repository, overlong, (uint32_t)sizeof(overlong), &size, words, sizeof(words)) == _framed_t::lost && strstr(words, "no header line") && !strchr(words, 'S'));
    // ... the header held ending in C2, what came now starting 9B: the two read as one U+009B, a CSI, escaped
    memset(repository.batch.header, 'h', 38);
    repository.batch.header[38] = (char)0xc2;
    repository.batch.header_length = 39;
    overlong[0] = (char)0x9b;
    CHECK(_frame(nullptr, &repository, overlong, (uint32_t)sizeof(overlong), &size, words, sizeof(words)) == _framed_t::lost && strstr(words, "\\xc2\\x9b") && _words_clean(words));

    // refs: a line that is no ref, quoted to its own end and not into the next
    const char refs_lines[] = "not a ref\nrefs/heads/next";
    char *refs_text = allocate_array<char>(g_allocator, sizeof(refs_lines) + 1);
    memcpy(refs_text, refs_lines, sizeof(refs_lines) - 1);
    refs_text[sizeof(refs_lines) - 1] = '\n';
    refs_text[sizeof(refs_lines)] = 0;
    refs_t refs = {};
    CHECK(!_refs_parse(g_allocator, refs_text, (uint32_t)sizeof(refs_lines), 40, true, &refs, words, sizeof(words)) && strstr(words, "\"not a ref\"") && !strstr(words, "next"));
    free(g_allocator, refs_text, sizeof(refs_lines) + 1);

    // a quoted path holding \000: refused, never a name with a zero inside
    const char *zero = "\"a\\000b\"";
    char out[64];
    size_t length = 0;
    CHECK(!_unquote(zero, strlen(zero), out, &length));

    // a mode of twelve octal digits: refused, never multiplied past 32 bits
    const char *long_mode[] = {"1 .M N... 777777777777 100644 100644 " H40 " " H40 " a.txt"};
    status_t status = {};
    CHECK(!_parse_records(long_mode, 1, 40, &status));

    // a record's bytes from 0x80 up: a UTF-8 C1 control (C2 9B, a CSI) and a lone 9B escaped, an é kept;
    // a cut at 60 inside C2 9B backs off to its start
    const char *c1[] = {"1 .M a\xc2\x9b"
                        "b\x9b"
                        "c\xc3\xa9"};
    uint32_t c1_length = 0;
    char *c1_text = _records(c1, 1, &c1_length);
    CHECK(!_status_parse(g_allocator, c1_text, c1_length, 40, &status, words, sizeof(words)) && strstr(words, "\"1 .M a\\xc2\\x9bb\\x9bc\xc3\xa9\"") && _words_clean(words));
    free(g_allocator, c1_text, (size_t)c1_length + 1);
    char cut_record[96];
    snprintf(cut_record, sizeof(cut_record), "1 .M %s\xc2\x9bz", "012345678901234567890123456789012345678901234567890123"); // 59 bytes, then C2 at the 60th
    const char *cut_c1[] = {cut_record};
    c1_text = _records(cut_c1, 1, &c1_length);
    CHECK(!_status_parse(g_allocator, c1_text, c1_length, 40, &status, words, sizeof(words)) && strstr(words, "\"1 .M 012345678901234567890123456789012345678901234567890123\"") && _words_clean(words));
    free(g_allocator, c1_text, (size_t)c1_length + 1);

    // a record's control bytes and backslash escaped in the words, never raw; a long one cut at 60 of its bytes
    const char *escaped[] = {"1 .M x\x1b[31mred\x7f a\\b"};
    uint32_t record_length = 0;
    char *text = _records(escaped, 1, &record_length);
    CHECK(!_status_parse(g_allocator, text, record_length, 40, &status, words, sizeof(words)) && strstr(words, "\"1 .M x\\x1b[31mred\\x7f a\\\\b\"") && !strchr(words, '\x1b') && !strchr(words, '\x7f'));
    free(g_allocator, text, (size_t)record_length + 1);
    char long_record[128];
    snprintf(long_record, sizeof(long_record), "1 .M %s", "0123456789012345678901234567890123456789012345678901234567890123456789");
    const char *cut[] = {long_record};
    text = _records(cut, 1, &record_length);
    CHECK(!_status_parse(g_allocator, text, record_length, 40, &status, words, sizeof(words)) && strstr(words, "\"1 .M 0123456789012345678901234567890123456789012345678901234\"")); // 60 bytes
    free(g_allocator, text, (size_t)record_length + 1);
}

// `--ignore-seeds FIRST COUNT`: the ignore oracle's fuzz alone, over those seeds at both folds - what
// tests/git/ignore_fuzz.cmake runs long, a chunk a run.
int main(int argument_count, char **arguments)
{
    bool ignore_only = argument_count == 4 && strcmp(arguments[1], "--ignore-seeds") == 0;
    uint32_t ignore_first = ignore_only ? (uint32_t)strtoul(arguments[2], nullptr, 10) : 1;
    uint32_t ignore_seeds = ignore_only ? (uint32_t)strtoul(arguments[3], nullptr, 10) : 20;
    tracking_allocator_t tracking = {};
    tracking_init(&tracking, {});
    allocator_t allocator = tracking_allocator(&tracking);
    tracking_set_scope(&tracking, "git-tests");
    CHECK(arena_fill_released()); // a use of an arena after its rewind or its trim reads 0xDD and fails, not what was there
    g_allocator = &allocator;

    if (!ignore_only)
    {
        test_version_rules();
        test_discovery_rules();
        test_unquote_rules();
        test_environment_rules();
        test_no_work_tree_rules();
        test_status_rules();
        test_blob_rules();
        test_entry_rules();
        test_changes_rules();
        test_hunks_rules();
        test_blame_rules();
        test_line_counts_rules();
        test_marker_sizes_rules();
        test_graph_rules();
        test_log_rules();
        test_refs_rules();
        test_worktrees_rules();
        test_stash_list_rules();
        test_switch_rules();
        test_sync_rules();
        test_ignore_sources_rules();
        test_quoted_rules();
    }

    char application[64];
    snprintf(application, sizeof(application), "git-tests-%u", (uint32_t)getpid());
    char *directory = filesystem::preferences_path(g_allocator, "pyco", application);
    CHECK(directory && realpath(directory, g_scratch));
    size_t scratch_length = strlen(g_scratch);
    if (scratch_length && g_scratch[scratch_length - 1] == '/')
    {
        g_scratch[scratch_length - 1] = 0;
    }
    _isolate();
    g_processes = process::create({.allocator = g_allocator, .name = "fixtures"});
    git::context_t context = git::create({.allocator = g_allocator});
    if (!git::is_valid(context))
    {
        // Never a quiet skip: a suite that cannot reach git says so and fails.
        g_failures++;
        printf("FAIL pyco-git-tests: no git of at least %u.%u to run on: %s\n", git::MINIMUM_VERSION.major, git::MINIMUM_VERSION.minor, error());
    }
    else if (ignore_only)
    {
        test_ignore_oracle(ignore_first, ignore_seeds, true);
        git::destroy(context);
    }
    else
    {
        test_create();
        test_program_outside_repository();
        test_open(context);
        test_repository_programs(context);
        test_lazy_fetch_stopped(context);
        test_blame_programs_stopped();
        test_mailmap_file_stopped();
        test_submodule_stops(context);
        test_words_escaped();
        test_environment(context);
        test_status(context);
        test_status_kept(context);
        test_status_locks(context);
        test_requests(context);
        test_blobs(context);
        test_checkout(context);
        test_trust(context);
        test_close_ends(context);
        test_index_writes(context);
        test_index_line_writes(context);
        test_branch_writes(context);
        test_stash_writes(context);
        test_whole_writes(context);
        test_sync(context);
        test_operation(context);
        test_conflict_checkout(context);
        test_commit(context);
        test_entries(context);
        test_unborn_head(context);
        test_views(context);
        test_changes(context);
        test_line_counts(context);
        test_marker_sizes(context);
        test_submodule_ignore(context);
        test_gutter(context);
        test_blame(context);
        test_log(context);
        test_log_stream();
        test_log_cut(context);
        test_log_path_parents(context);
        test_log_dates(context);
        test_blame_dates(context);
        test_commit_changes(context);
        test_hunks_between(context);
        test_refs(context);
        test_worktrees(context);
        test_ignore_sources(context);
        test_ignore_sources_chain(context);
        test_refused_rooms();
        test_blob_threads(context);
        test_blame_threads(context);
        test_blob_stall();
        test_ignore_oracle(ignore_first, ignore_seeds, true);
        test_ignore_walk_oracle();
        git::destroy(context);
    }
    process::destroy(g_processes);
    if (directory)
    {
        filesystem::remove_recursive(directory);
        free(g_allocator, directory, strlen(directory) + 1);
    }

    CHECK(tracking_check(&tracking));
    tracking_stats_t stats = tracking_stats(&tracking);
    CHECK(stats.live_count == 0);
    CHECK(stats.canary_failures == 0 && stats.unknown_frees == 0); // a block freed written past its end, or a free of one never given
    if (stats.live_count)
    {
        tracking_report(&tracking, log_level_t::error);
    }
    tracking_free(&tracking);

    printf("pyco-git-tests: %llu check(s), %llu failure(s)\n", (unsigned long long)g_checks, (unsigned long long)g_failures);
    test_peak_memory_print("pyco-git-tests");
    return g_failures ? 1 : 0;
}
