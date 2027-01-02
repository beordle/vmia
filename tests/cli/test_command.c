// The command line's syntax (runtime/cli/command.h) and the debugging switches
// (runtime/core/util/debug_options.h).

#include "check.h"

#include "cli/command.h"
#include "cli/environment.h"
#include "core/util/debug_options.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

// One command line of at most 63 words, each in memory of its own that the parser may cut.
typedef struct {
    char *argv[64];
    int argc;
    VmiaCommand command;
    char error[160];
    int result;
} Line;

static Line parse(const char *first, ...) {
    Line line = {.argv = {strdup("vmia")}, .argc = 1};
    va_list words;
    va_start(words, first);
    for (const char *word = first; word; word = va_arg(words, const char *)) {
        if (line.argc == 63) abort();
        line.argv[line.argc++] = strdup(word);
    }
    va_end(words);
    line.result = vmia_command_parse(line.argc, line.argv, &line.command, line.error, sizeof(line.error));
    return line;
}

static void done(Line *line) {
    vmia_command_free(&line->command);
    for (int i = 0; i < line->argc; ++i) free(line->argv[i]);
}

#define CHECK_STR(actual, expected)                                                             \
    do {                                                                                        \
        const char *check_a_ = (actual), *check_e_ = (expected);                                \
        if (!check_a_ || strcmp(check_a_, check_e_)) {                                          \
            fprintf(stderr, "%s:%d: %s is \"%s\", expected \"%s\"\n", __FILE__, __LINE__, #actual, \
                    check_a_ ? check_a_ : "(null)", check_e_);                                  \
            ++check_failures;                                                                   \
        }                                                                                       \
    } while (0)

// The line is refused, with a message that holds `part`.
#define CHECK_REFUSED(line, part)                                                                  \
    do {                                                                                           \
        Line check_l_ = (line);                                                                    \
        if (check_l_.result != -1 || !strstr(check_l_.error, (part))) {                            \
            fprintf(stderr, "%s:%d: result %d, error \"%s\", expected a refusal with \"%s\"\n",    \
                    __FILE__, __LINE__, check_l_.result, check_l_.error, (part));                  \
            ++check_failures;                                                                      \
        }                                                                                          \
        done(&check_l_);                                                                           \
    } while (0)

static void test_shell(void) {
    Line line = parse(NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_RUN);
    CHECK(line.command.shell);
    CHECK_EQ(line.command.spec.root_kind, RUN_ROOT_IMAGE);
    CHECK(!line.command.spec.image);
    CHECK_EQ(line.command.spec.argv.count, 0);
    done(&line);

    line = parse("shell", "-e", "A=1", "--", "ls", "-l", NULL);
    CHECK_EQ(line.result, 0);
    CHECK(line.command.shell);
    CHECK_EQ(line.command.spec.env.count, 1);
    CHECK_EQ(line.command.spec.argv.count, 2);
    CHECK_STR(line.command.spec.argv.items[1], "-l");
    done(&line);

    // Without "--" the first word that is no setting starts the command, and its own options are its own.
    line = parse("shell", "tree", "--version", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.spec.argv.count, 2);
    done(&line);

    CHECK_REFUSED(parse("shell", "--root", "/srv", NULL), "default environment");
    CHECK_REFUSED(parse("shell", "--upper", "/srv", NULL), "default environment");
}

// `vmia shell` is the run of the default environment (cli/environment.h).
static void test_default_environment(void) {
    DefaultEnvironment environment;
    CHECK_EQ(default_environment_paths("/home/u/.vmia", &environment), 0);
    CHECK_STR(environment.image, "/home/u/.vmia/images/default");
    CHECK_STR(environment.root, "/home/u/.vmia/images/default/rootfs");
    CHECK_STR(environment.home, "/home/u/.vmia/home");
    CHECK_STR(environment.layer, "/home/u/.vmia/packages");
    CHECK_STR(environment.downloads, "/home/u/.vmia/cache/downloads");
    char *long_path = malloc(ENVIRONMENT_PATH_MAX);
    memset(long_path, 'a', ENVIRONMENT_PATH_MAX - 1);
    long_path[ENVIRONMENT_PATH_MAX - 1] = 0;
    DefaultEnvironment too_long;
    CHECK_EQ(default_environment_paths(long_path, &too_long), -1);
    free(long_path);

    const DefaultArchive *archive = default_environment_archive("linux/amd64");
    CHECK(archive && strstr(archive->url, archive->name) && strlen(archive->sha256) == 64);
    CHECK(archive && !strncmp(archive->url, "https://", 8)); // CHECK goes on after a failure
    CHECK(default_environment_archive("linux/arm64"));
    CHECK(!default_environment_archive("linux/riscv64"));

    static const RunHost with_cache = {.platform = "linux/amd64", .cache_policy = true};
    static const RunHost without_cache = {.platform = "linux/amd64"};

    // No command: a login shell in home, on the caller's terminal.
    Line line = parse(NULL);
    RunSpec *spec = &line.command.spec;
    CHECK_EQ(default_environment_spec(spec, &environment, &with_cache, true), 0);
    CHECK_EQ(spec->root_kind, RUN_ROOT_DIRECTORY);
    CHECK_STR(spec->root.host, environment.root);
    CHECK_STR(spec->root.guest, "/");
    CHECK(spec->root.read_only);
    CHECK_STR(spec->upper, environment.layer);
    CHECK_EQ(spec->mount_count, 1);
    CHECK_STR(spec->mounts[0].host, environment.home);
    CHECK_STR(spec->mounts[0].guest, "/root");
    CHECK_EQ(spec->mounts[0].cache, RUN_CACHE_REVALIDATE);
    CHECK_STR(spec->cwd, "/root");
    CHECK_EQ(spec->argv.count, 2);
    CHECK_STR(spec->argv.items[0], "/bin/sh");
    CHECK_STR(spec->argv.items[1], "-l");
    CHECK(spec->interactive && spec->tty);
    char message[160];
    CHECK_EQ(run_spec_check(spec, &with_cache, message, sizeof(message)), 0);
    done(&line);

    // Its input is not a terminal (a pipe): the shell reads it without one, unless -t asks.
    line = parse(NULL);
    spec = &line.command.spec;
    CHECK_EQ(default_environment_spec(spec, &environment, &with_cache, false), 0);
    CHECK(spec->interactive && !spec->tty);
    done(&line);
    line = parse("shell", "-t", NULL);
    spec = &line.command.spec;
    CHECK_EQ(default_environment_spec(spec, &environment, &with_cache, false), 0);
    CHECK(spec->interactive && spec->tty);
    done(&line);

    // A command runs as run runs it; the user's settings stay, and a -v at /root takes home's place.
    line = parse("shell", "-w", "/tmp", "-v", "/srv/data:/data", "--", "apk", "add", "tree", NULL);
    spec = &line.command.spec;
    CHECK_EQ(default_environment_spec(spec, &environment, &without_cache, true), 0);
    CHECK_STR(spec->cwd, "/tmp");
    CHECK_EQ(spec->mount_count, 2);
    CHECK_STR(spec->mounts[1].guest, "/root");
    CHECK_EQ(spec->mounts[1].cache, RUN_CACHE_DEFAULT);
    CHECK_EQ(spec->argv.count, 3);
    CHECK_STR(spec->argv.items[0], "apk");
    CHECK(!spec->interactive && !spec->tty);
    CHECK_EQ(run_spec_check(spec, &without_cache, message, sizeof(message)), 0);
    done(&line);

    line = parse("shell", "-v", "/srv/me:/root", "true", NULL);
    spec = &line.command.spec;
    CHECK_EQ(default_environment_spec(spec, &environment, &with_cache, true), 0);
    CHECK_EQ(spec->mount_count, 1);
    CHECK_STR(spec->mounts[0].host, "/srv/me");
    done(&line);
}

static void test_run_image(void) {
    Line line = parse("run", "-it", "--rm", "--name", "web", "alpine", "sh", "-c", "echo hi", NULL);
    CHECK_EQ(line.result, 0);
    const RunSpec *spec = &line.command.spec;
    CHECK_EQ(line.command.kind, VMIA_RUN);
    CHECK(!line.command.shell);
    CHECK(spec->interactive && spec->tty && spec->remove && !spec->detach);
    CHECK_STR(spec->name, "web");
    CHECK_STR(spec->image, "alpine");
    CHECK_EQ(spec->argv.count, 3);
    CHECK_STR(spec->argv.items[0], "sh");
    CHECK_STR(spec->argv.items[2], "echo hi");
    CHECK(!spec->tty_cols && !spec->tty_rows);
    done(&line);

    // The size of the terminal vmia makes.
    line = parse("run", "-t", "--tty-size", "132x43", "alpine", "sh", NULL);
    CHECK_EQ(line.result, 0);
    CHECK(line.command.spec.tty && line.command.spec.tty_cols == 132 && line.command.spec.tty_rows == 43);
    done(&line);
    CHECK_REFUSED(parse("run", "--tty-size", "80", "alpine", NULL), "--tty-size");
    CHECK_REFUSED(parse("run", "--tty-size", "0x24", "alpine", NULL), "--tty-size");
    CHECK_REFUSED(parse("run", "--tty-size", "80x24x", "alpine", NULL), "--tty-size");

    // An image alone runs its default command.
    line = parse("run", "alpine", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.spec.argv.count, 0);
    done(&line);

    line = parse("run", "alpine", "--", "-x", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.spec.argv.count, 1);
    CHECK_STR(line.command.spec.argv.items[0], "-x");
    done(&line);

    CHECK_REFUSED(parse("run", NULL), "image or --root");
    CHECK_REFUSED(parse("run", "--upper", "/u", "alpine", NULL), "--upper goes with --root");
    CHECK_REFUSED(parse("run", "-t", "-d", "alpine", NULL), "-t and -d");
}

static void test_run_root(void) {
    Line line = parse("run", "--root", "/srv/alpine", "--upper=/srv/changes", "/bin/busybox", "ls", NULL);
    CHECK_EQ(line.result, 0);
    const RunSpec *spec = &line.command.spec;
    CHECK_EQ(spec->root_kind, RUN_ROOT_DIRECTORY);
    CHECK_STR(spec->root.host, "/srv/alpine");
    CHECK_STR(spec->root.guest, "/");
    CHECK(!spec->root.read_only && !spec->root.immutable);
    CHECK_EQ(spec->root.cache, RUN_CACHE_DEFAULT);
    CHECK_STR(spec->upper, "/srv/changes");
    CHECK(!spec->image);
    CHECK_EQ(spec->argv.count, 2);
    CHECK_STR(spec->argv.items[0], "/bin/busybox");
    done(&line);

    line = parse("run", "--root", "/srv/alpine:immutable", "--", "/bin/true", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_STR(line.command.spec.root.host, "/srv/alpine");
    CHECK(line.command.spec.root.immutable && line.command.spec.root.read_only);
    done(&line);

    line = parse("run", "--root", "/srv/alpine:ro,cache=revalidate", "/bin/true", NULL);
    CHECK_EQ(line.result, 0);
    CHECK(line.command.spec.root.read_only && !line.command.spec.root.immutable);
    CHECK_EQ(line.command.spec.root.cache, RUN_CACHE_REVALIDATE);
    done(&line);

    // What follows the last colon is the mode only when it reads as one: a Windows root keeps its drive.
    line = parse("run", "--root", "C:\\vm\\root", "/bin/true", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_STR(line.command.spec.root.host, "C:\\vm\\root");
    done(&line);
    line = parse("run", "--root", "C:\\vm\\root:cache=none", "/bin/true", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_STR(line.command.spec.root.host, "C:\\vm\\root");
    CHECK_EQ(line.command.spec.root.cache, RUN_CACHE_NONE);
    done(&line);

    // The host's own root, and a program with no arguments.
    line = parse("run", "--root", "/", "/bin/echo", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_STR(line.command.spec.root.host, "/");
    CHECK_EQ(line.command.spec.argv.count, 1);
    done(&line);
}

static void test_cloudfs(void) {
    char message[256];
    static const RunHost host = {.platform = "linux/amd64", .cloudfs = true}, other = {.platform = "linux/amd64"};
    Line line = parse("run", "--root", "/", "-v", "/srv/s1:/root/.codex:cloudfs=2G", "/bin/true", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_STR(line.command.spec.mounts[0].host, "/srv/s1");
    CHECK_STR(line.command.spec.mounts[0].guest, "/root/.codex");
    CHECK_EQ(line.command.spec.mounts[0].cloudfs, (uint64_t)2 << 30);
    CHECK_EQ(run_spec_check(&line.command.spec, &host, message, sizeof(message)), 0);
    CHECK(run_spec_check(&line.command.spec, &other, message, sizeof(message)) != 0);
    done(&line);
    line = parse("run", "--root", "/", "-v", "/s:/d:ro,cloudfs=512M", "/bin/true", NULL);
    CHECK_EQ(line.result, 0);
    CHECK(run_spec_check(&line.command.spec, &host, message, sizeof(message)) != 0);
    done(&line);
    // Not a size: then it is no mode, and part of the guest's path, which has to be absolute.
    line = parse("run", "--root", "/", "-v", "/s:/d:cloudfs=2X", "/bin/true", NULL);
    CHECK(line.result != 0 || !line.command.spec.mounts[0].cloudfs);
    done(&line);
}

static void test_mounts(void) {
    Line line = parse("run", "-v", "/data:/mnt/data", "-v", "/etc/ssl:/etc/ssl:ro", "-v", "C:\\work:/work:rw,cache=none",
                      "-v", "/a:b:/c", "alpine", NULL);
    CHECK_EQ(line.result, 0);
    const RunSpec *spec = &line.command.spec;
    CHECK_EQ(spec->mount_count, 4);
    if (spec->mount_count == 4) {
        CHECK_STR(spec->mounts[0].host, "/data");
        CHECK_STR(spec->mounts[0].guest, "/mnt/data");
        CHECK(!spec->mounts[0].read_only);
        CHECK_STR(spec->mounts[1].guest, "/etc/ssl");
        CHECK(spec->mounts[1].read_only);
        CHECK_STR(spec->mounts[2].host, "C:\\work");
        CHECK_STR(spec->mounts[2].guest, "/work");
        CHECK_EQ(spec->mounts[2].cache, RUN_CACHE_NONE);
        // The guest path starts at the last colon that a slash follows.
        CHECK_STR(spec->mounts[3].host, "/a:b");
        CHECK_STR(spec->mounts[3].guest, "/c");
    }
    done(&line);

    CHECK_REFUSED(parse("run", "-v", "/data", "alpine", NULL), "HOST:GUEST");
    CHECK_REFUSED(parse("run", "-v", "/data:relative", "alpine", NULL), "HOST:GUEST");
    CHECK_REFUSED(parse("run", "-v", ":/guest", "alpine", NULL), "host directory is empty");
    // Kept names and a cache policy contradict each other.
    CHECK_REFUSED(parse("run", "-v", "/data:/d:immutable,cache=none", "alpine", NULL), "immutable");
    CHECK_REFUSED(parse("run", "--root", "/srv:immutable,cache=trust", "/bin/true", NULL), "immutable");
    CHECK_REFUSED(parse("run", "-v", "/data:/d:readonly", "alpine", NULL), "unknown mode readonly");
}

static void test_settings(void) {
    Line line = parse("run", "--cpu", "x86-64-v3", "--insn-policy=cpuid=emulate,rdtsc=emulate", "--egress",
                      "socks5://127.0.0.1:1080", "--dns", "*.ads.example nxdomain", "-p", "8080:80", "-p",
                      "127.0.0.1:5353:53/udp", "--user", "1000:1000", "--allow-setuid", "--platform", "linux/amd64",
                      "--record", "/tmp/run.vmtrace", "--record-full", "--record-tid", "42",
                      "--trace=fs,net", "--debug", "shadow-stats", "--debug", "shadow-banks=4", "--gui", "--audio",
                      "--serial", "COM7", "/dev/ttyUSB0", "--sandbox", "none", "-w", "/work", "-e", "A=1", "-e", "HOME",
                      "--env-host", "alpine", NULL);
    CHECK_EQ(line.result, 0);
    const RunSpec *spec = &line.command.spec;
    CHECK_STR(spec->cpu, "x86-64-v3");
    // Only the first "=" divides a setting from its value.
    CHECK_STR(spec->insn_policy, "cpuid=emulate,rdtsc=emulate");
    CHECK_STR(spec->egress, "socks5://127.0.0.1:1080");
    CHECK_STR(spec->dns, "*.ads.example nxdomain");
    CHECK_EQ(spec->publish.count, 2);
    CHECK_STR(spec->user, "1000:1000");
    CHECK(spec->allow_setuid && spec->audio && spec->env_host);
    CHECK_STR(spec->platform, "linux/amd64");
    CHECK_STR(spec->trace, "fs,net");
    CHECK_STR(spec->record, "/tmp/run.vmtrace");
    CHECK_EQ(spec->record_full, 1);
    CHECK_EQ(spec->record_tid, 42);
    CHECK_REFUSED(parse("run", "--record", "relative", "image", NULL), "absolute path");
    CHECK_REFUSED(parse("run", "--record-tid", "0", "image", NULL), "TID");
    CHECK_EQ(spec->debug.count, 2);
    CHECK_STR(spec->gui, "");
    CHECK_EQ(spec->serial_count, 1);
    if (spec->serial_count == 1) {
        CHECK_STR(spec->serials[0].host, "COM7");
        CHECK_STR(spec->serials[0].guest, "/dev/ttyUSB0");
    }
    CHECK_STR(spec->sandbox, "none");
    CHECK_STR(spec->cwd, "/work");
    CHECK_EQ(spec->env.count, 2);
    CHECK(!line.command.debug_help);
    done(&line);

    // --trace and --gui take a value only behind "=": the next word is not theirs.
    line = parse("run", "--trace", "--gui=scale=2", "alpine", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_STR(line.command.spec.trace, "");
    CHECK_STR(line.command.spec.gui, "scale=2");
    CHECK_STR(line.command.spec.image, "alpine");
    done(&line);

    line = parse("run", "--debug", "help", NULL);
    CHECK_EQ(line.result, 0);
    CHECK(line.command.debug_help);
    done(&line);

    CHECK_REFUSED(parse("run", "--frobnicate", "alpine", NULL), "unknown option --frobnicate");
    CHECK_REFUSED(parse("run", "--cpu", NULL), "--cpu needs a value");
    CHECK_REFUSED(parse("run", "--serial", "COM7", NULL), "--serial needs two values");
    CHECK_REFUSED(parse("run", "--audio=yes", "alpine", NULL), "--audio takes no value");
    CHECK_REFUSED(parse("run", "--platform", "linux/riscv64", "alpine", NULL), "--platform must be");
    CHECK_REFUSED(parse("run", "--name", "a/b", "alpine", NULL), "--name");
    CHECK_REFUSED(parse("run", "--name", ".hidden", "alpine", NULL), "--name");
    CHECK_REFUSED(parse("run", "-e", "=1", "alpine", NULL), "-e");
    CHECK_REFUSED(parse("run", "-iv", "alpine", NULL), "not a group of flags");
    // A setting of another command.
    CHECK_REFUSED(parse("run", "--remap", "/", "alpine", NULL), "run does not take --remap");
}

static void test_environment(void) {
    char *caller[] = {"TERM=xterm", "HOME=/home/me", "SECRET=1", "EDITOR=vi", NULL};
    RunSpec spec = {0};
    RunStrings env;
    // The guest's own, and the caller's terminal type.
    CHECK_EQ(run_spec_environment(&spec, caller, &env), 0);
    CHECK_EQ(env.count, 4);
    if (env.count == 4) {
        CHECK(!strncmp(env.items[0], "PATH=/usr/local/sbin:", 21));
        CHECK_STR(env.items[1], "HOME=/root");
        CHECK_STR(env.items[2], "LANG=C.UTF-8");
        CHECK_STR(env.items[3], "TERM=xterm");
    }
    free(env.items);

    spec.gui = "host";
    CHECK_EQ(run_spec_environment(&spec, caller, &env), 0);
    CHECK_EQ(env.count, 4);
    free(env.items);
    spec.gui = "";
    CHECK_EQ(run_spec_environment(&spec, caller, &env), 0);
    CHECK_EQ(env.count, 7);
    if (env.count == 7) {
        CHECK_STR(env.items[4], "XDG_RUNTIME_DIR=" RUN_DISPLAY_RUNTIME_DIR);
        CHECK_STR(env.items[5], "WAYLAND_DISPLAY=" RUN_DISPLAY_WAYLAND);
        CHECK_STR(env.items[6], "DISPLAY=:0");
    }
    free(env.items);
    spec.gui = NULL;

    // -e sets, passes on, replaces what is there, and is nothing for a name the caller lacks.
    const char *settings[] = {"A=1", "EDITOR", "HOME=/work", "MISSING", "A=2"};
    spec.env = (RunStrings){settings, 5};
    CHECK_EQ(run_spec_environment(&spec, caller, &env), 0);
    CHECK_EQ(env.count, 6);
    if (env.count == 6) {
        CHECK_STR(env.items[1], "HOME=/work");
        CHECK_STR(env.items[4], "A=2");
        CHECK_STR(env.items[5], "EDITOR=vi");
    }
    free(env.items);

    spec.env_host = true;
    CHECK_EQ(run_spec_environment(&spec, caller, &env), 0);
    CHECK_EQ(env.count, 5);
    if (env.count == 5) {
        CHECK_STR(env.items[1], "HOME=/work");
        CHECK_STR(env.items[2], "SECRET=1");
        CHECK_STR(env.items[4], "A=2");
    }
    free(env.items);
    spec.env = (RunStrings){0};
}

static const char *const one_sandbox[] = {"none", NULL};
static const char *const two_sandboxes[] = {"appcontainer", "none", NULL};
// A host with nothing a host may lack, and one with all of it.
static const RunHost bare_host = {.platform = "linux/amd64", .sandboxes = one_sandbox};
static const RunHost snapshot_host = {.platform = "linux/amd64", .sandboxes = one_sandbox, .snapshot = true};
// A host with images by name (the WebAssembly host's, which its embedder hands it).
static const RunHost image_host = {.platform = "linux/amd64", .sandboxes = one_sandbox, .images = true, .snapshot = true};
static const RunHost full_host = {
    .platform = "linux/amd64", .sandboxes = two_sandboxes, .empty_root = true, .pack_root = true,
    .cache_policy = true, .publish = true, .names = true, .detach = true, .gui = true, .audio = true, .serial = true,
    .snapshot = true,
};

// What run_spec_check says of the command line `line` on `host`: "" when the host can start it.
static const char *checked(Line line, const RunHost *host) {
    static char message[256];
    message[0] = 0;
    CHECK_EQ(line.result, 0);
    int result = run_spec_check(&line.command.spec, host, message, sizeof(message));
    CHECK_EQ(result, message[0] ? -1 : 0);
    done(&line);
    return message;
}

// The command line `line` with its --root a file: the command line finds that out before it
// checks (cli/main.c), which a test does not look for on the disk.
static Line as_pack(Line line) {
    if (line.command.spec.root_kind == RUN_ROOT_DIRECTORY) line.command.spec.root_kind = RUN_ROOT_PACK;
    return line;
}

#define CHECK_HOST(line, host, part)                                                              \
    do {                                                                                          \
        const char *said = checked(line, host);                                                   \
        if (*(part) ? !strstr(said, part) : *said) {                                              \
            fprintf(stderr, "%s:%d: the host said \"%s\", expected \"%s\"\n", __FILE__, __LINE__, said, part); \
            ++check_failures;                                                                     \
        }                                                                                         \
    } while (0)

static void test_host(void) {
    CHECK_HOST(as_pack(parse("run", "--handoff", "--root", "a.pack", "/bin/a", NULL)), &full_host, "");
    CHECK_HOST(as_pack(parse("restore", "--standby", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "--root", "a.pack", "a", NULL)),
               &snapshot_host, "foreground --handoff");
    CHECK_HOST(parse("run", "--handoff", "--root", "/srv", "/bin/a", NULL), &snapshot_host, "local root pack");
    CHECK_HOST(as_pack(parse("restore", "--handoff", "--root", "a.pack", "https://srv/a", NULL)),
               &snapshot_host, "local snapshot");
    CHECK_HOST(as_pack(parse("restore", "--handoff", "--remap", "/", "--root", "a.pack", "a", NULL)),
               &snapshot_host, "cannot use");
    CHECK_HOST(as_pack(parse("run", "--handoff", "-v", "/data:/data:ro", "--root", "a.pack", "/a", NULL)),
               &snapshot_host, "cannot use");
    // What every host takes.
    CHECK_HOST(parse("run", "--root", "/srv", "/bin/true", NULL), &bare_host, "");
    CHECK_HOST(parse("run", "--sandbox", "none", "--platform", "linux/amd64", "--root", "/srv", "/bin/true", NULL),
               &bare_host, "");
    CHECK_HOST(parse("restore", "--root", "/srv", "app.snap", NULL), &snapshot_host, "");
    CHECK_HOST(parse("restore", "--root", "/srv", "app.snap", NULL), &bare_host,
               "vmia restore: is not available on this host yet");
    // What a host may lack is refused by the setting's name, the same on every host.
    CHECK_HOST(parse("run", "-d", "--root", "/srv", "/bin/true", NULL), &bare_host, "-d: is not available on this host yet");
    CHECK_HOST(parse("run", "--name", "app", "--root", "/srv", "/bin/true", NULL), &bare_host, "--name: is not available");
    CHECK_HOST(parse("run", "--name", "app", "--root", "/srv", "/bin/true", NULL), &full_host, "");
    CHECK_HOST(parse("run", "-p", "80:80", "--root", "/srv", "/bin/true", NULL), &bare_host, "-p: is not available");
    CHECK_HOST(parse("run", "--gui", "--root", "/srv", "/bin/true", NULL), &bare_host, "--gui: is not available");
    CHECK_HOST(parse("run", "--gui=host", "--root", "/srv", "/bin/true", NULL), &full_host, "--gui=host:");
    RunHost bridge_host = full_host;
    bridge_host.gui_host = true;
    CHECK_HOST(parse("run", "--gui=host", "--root", "/srv", "/bin/true", NULL), &bridge_host, "");
    // An instance's screen (--gui=screen=WxH, core/instance/screen.h) where the host can show one.
    CHECK_HOST(parse("run", "--gui=screen=720x1280,wayland=off", "--root", "/srv", "/bin/true", NULL), &full_host,
               "--gui=screen: is not available");
    RunHost screen_host = full_host;
    screen_host.gui_screen = true;
    CHECK_HOST(parse("run", "--gui=headless,screen=720x1280,wayland=off", "--root", "/srv", "/bin/true", NULL),
               &screen_host, "");
    CHECK_HOST(parse("run", "--gui=screen=720", "--root", "/srv", "/bin/true", NULL), &screen_host,
               "--gui=screen: takes WIDTHxHEIGHT");
    CHECK_HOST(parse("run", "--gui=screen=0x10", "--root", "/srv", "/bin/true", NULL), &screen_host,
               "--gui=screen: takes WIDTHxHEIGHT");
    CHECK_HOST(parse("run", "--gui=wayland=maybe", "--root", "/srv", "/bin/true", NULL), &screen_host,
               "--gui=wayland: is on or off");
    CHECK_HOST(parse("run", "--gui=headless,host", "--root", "/srv", "/bin/true", NULL), &screen_host,
               "--gui: names more than one display");
    CHECK_HOST(parse("run", "--gui=colour=red", "--root", "/srv", "/bin/true", NULL), &screen_host,
               "--gui: unknown setting colour");
    RunGui gui;
    char why[128];
    CHECK_EQ(run_gui_parse("headless,screen=64x48,wayland=off", &gui, why, sizeof(why)), 0);
    CHECK_STR(gui.display, "headless");
    CHECK_EQ(gui.screen_width, 64u);
    CHECK_EQ(gui.screen_height, 48u);
    CHECK_EQ(gui.wayland, false);
    CHECK_EQ(run_gui_parse("", &gui, why, sizeof(why)), 0);
    CHECK_EQ(gui.wayland, true);
    CHECK_EQ(gui.screen_width, 0u);
    CHECK_HOST(parse("run", "--audio", "--root", "/srv", "/bin/true", NULL), &bare_host, "--audio: is not available");
    CHECK_HOST(parse("run", "--serial", "COM7", "/dev/ttyUSB0", "--root", "/srv", "/bin/true", NULL), &bare_host,
               "--serial: is not available");
    CHECK_HOST(parse("run", "--root", "/srv:cache=none", "/bin/true", NULL), &bare_host, "--root with cache=");
    CHECK_HOST(parse("run", "-v", "/data:/d:cache=trust", "--root", "/srv", "/bin/true", NULL), &bare_host, "-v with cache=");
    CHECK_HOST(parse("run", "--platform", "linux/arm64", "--root", "/srv", "/bin/true", NULL), &bare_host,
               "--platform: this vmia runs linux/amd64");
    CHECK_HOST(parse("run", "--sandbox", "appcontainer", "--root", "/srv", "/bin/true", NULL), &bare_host,
               "--sandbox: this host takes none");
    CHECK_HOST(parse("run", "--sandbox", "jail", "--root", "/srv", "/bin/true", NULL), &full_host,
               "--sandbox: this host takes appcontainer, none");
    CHECK_HOST(parse("run", "-d", "-p", "80:80", "--gui", "--audio", "--serial", "COM7", "/dev/ttyUSB0", "--sandbox",
                     "appcontainer", "-v", "/data:/d:cache=trust", "--root", "/srv:cache=none", "/bin/true", NULL),
               &full_host, "");
    // The root: a directory everywhere; the empty one where the host has it; an image by name where
    // the host has images.
    CHECK_HOST(parse("run", "scratch", "/t/program", NULL), &full_host, "");
    CHECK_HOST(parse("run", "scratch", "/t/program", NULL), &bare_host, "scratch: this vmia carries no images yet");
    CHECK_HOST(parse("run", "alpine", "/bin/true", NULL), &full_host, "alpine: this vmia carries no images yet");
    CHECK_HOST(parse("run", "alpine", "/bin/true", NULL), &image_host, "");
    CHECK_HOST(parse("run", "alpine", NULL), &image_host, "name the program");
    CHECK_HOST(parse("restore", "app.snap", NULL), &image_host, "a restore needs the root");
    CHECK_HOST(parse("restore", "app.snap", NULL), &full_host, "");
    CHECK_HOST(parse("restore", "app.snap", NULL), &snapshot_host, "a restore needs the root");
    // A rootfs pack where the host has it: changes in memory, :ro alone, or --upper over it, :ro or
    // not; nothing that only a directory has.
    CHECK_HOST(as_pack(parse("run", "--root", "/srv.pack", "/bin/true", NULL)), &full_host, "");
    CHECK_HOST(as_pack(parse("run", "--root", "/srv.pack:ro", "--upper", "/up", "/bin/true", NULL)), &full_host, "");
    CHECK_HOST(as_pack(parse("restore", "--root", "/srv.pack", "app.snap", NULL)), &full_host, "");
    CHECK_HOST(as_pack(parse("run", "--root", "/srv.pack", "/bin/true", NULL)), &bare_host,
               "--root with a rootfs pack: is not available");
    CHECK_HOST(as_pack(parse("run", "--root", "/srv.pack:immutable", "/bin/true", NULL)), &full_host,
               "a rootfs pack never changes");
    CHECK_HOST(as_pack(parse("run", "--root", "/srv.pack:cache=none", "/bin/true", NULL)), &full_host,
               "cache= is for a directory");
    // --upper over a directory, read-only or not, on every host.
    CHECK_HOST(parse("run", "--root", "/srv:ro", "--upper", "/up", "/bin/true", NULL), &bare_host, "");
    // A program: a snapshot has its own, an empty root has none.
    CHECK_HOST(parse("run", "scratch", NULL), &full_host, "name the program");

    RunSpec spec = {0};
    CHECK(!run_spec_trace(&spec));
    spec.trace = "";
    CHECK_STR(run_spec_trace(&spec), "all");
    spec.trace = "fs,net";
    CHECK_STR(run_spec_trace(&spec), "fs,net");
    CHECK_STR(run_spec_sandbox(&spec, &full_host), "appcontainer");
    spec.sandbox = "none";
    CHECK_STR(run_spec_sandbox(&spec, &full_host), "none");
}

// A snapshot from another machine's URL: vmia restore names its host and asks, unless --yes.
static void test_restore_trust(void) {
    char host[64];
    CHECK(vmia_restore_remote_host("https://play.wisp.me/s/abc", host, sizeof(host)));
    CHECK_STR(host, "play.wisp.me");
    CHECK(vmia_restore_remote_host("HTTP://User:pw@Example.COM:8080/a?b#c", host, sizeof(host)));
    CHECK_STR(host, "example.com");
    CHECK(vmia_restore_remote_host("tcp://10.0.0.2:9000", host, sizeof(host)));
    CHECK_STR(host, "10.0.0.2");
    CHECK(vmia_restore_remote_host("https://[2001:db8::1]:443/x", host, sizeof(host)));
    CHECK_STR(host, "[2001:db8::1]");
    CHECK(vmia_restore_remote_host("http://127.0.0.1.evil.example/x", host, sizeof(host)));
    CHECK(vmia_restore_remote_host("http://localhost@evil.example/x", host, sizeof(host)));
    CHECK_STR(host, "evil.example");
    CHECK(!vmia_restore_remote_host("http://127.0.0.1:8080/a.snap", host, sizeof(host)));
    CHECK(!vmia_restore_remote_host("http://127.1.2.3/a.snap", host, sizeof(host)));
    CHECK(!vmia_restore_remote_host("http://LocalHost/a.snap", host, sizeof(host)));
    CHECK(!vmia_restore_remote_host("http://[::1]:80/a.snap", host, sizeof(host)));
    CHECK(!vmia_restore_remote_host("app.snap", host, sizeof(host)));
    CHECK(!vmia_restore_remote_host("/srv/app.snap", host, sizeof(host)));
    CHECK(!vmia_restore_remote_host("C:\\snaps\\app.snap", host, sizeof(host)));
    Line yes = parse("restore", "--yes", "--root", "/srv", "https://play.wisp.me/s/abc", NULL);
    CHECK_EQ(yes.result, 0);
    CHECK(yes.command.yes);
    done(&yes);
    Line no = parse("restore", "--root", "/srv", "app.snap", NULL);
    CHECK_EQ(no.result, 0);
    CHECK(!no.command.yes);
    done(&no);
    CHECK_REFUSED(parse("run", "--yes", "--root", "/srv", "/bin/true", NULL), "does not take");
}

static void test_restore(void) {
    CHECK_REFUSED(parse("run", "--standby", "scratch", "a", NULL), "does not take");
    CHECK_REFUSED(parse("restore", "--standby", "bad", "a", NULL), "snapshot SHA-256");
    Line staged = parse("restore", "--handoff", "--standby", "-", "--root", "base.pack", "pending.snap", NULL);
    CHECK_EQ(staged.result, 0);
    CHECK_STR(staged.command.spec.standby, "-");
    done(&staged);
    Line pinned = parse("restore", "--handoff", "--standby", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "--lazy", "--root", "base.pack:ro", "app.snap", NULL);
    CHECK_EQ(pinned.result, 0);
    CHECK(pinned.command.spec.standby && pinned.command.spec.handoff && pinned.command.spec.restore_lazy && pinned.command.spec.root.read_only);
    done(&pinned);
    CHECK_REFUSED(parse("preflight", "--handoff", "app.snap", NULL), "does not take");
    Line check = parse("preflight", "--root", "/x.pack:ro", "-v", "C:/src:/work:ro", "app.snap", NULL);
    CHECK_EQ(check.result, 0);
    CHECK_EQ(check.command.kind, VMIA_PREFLIGHT);
    CHECK_STR(check.command.snapshot, "app.snap");
    CHECK(!check.command.spec.restore);
    CHECK_EQ(check.command.spec.mount_count, 1);
    CHECK_STR(check.command.spec.mounts[0].guest, "/work");
    CHECK(check.command.spec.mounts[0].read_only && check.command.spec.root.read_only);
    done(&check);
    CHECK_REFUSED(parse("preflight", NULL), "one snapshot");
    CHECK_REFUSED(parse("preflight", "--remap", "/", "x", NULL), "does not take");
    CHECK_REFUSED(parse("preflight", "--root", "/a", "--root", "/b", "x", NULL), "duplicate");

    Line line = parse("restore", "--name", "web", "--root", "/srv/alpine", "--remap", "/", "--remap", "/data",
                      "s3://bucket/app.snap", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_RESTORE);
    CHECK_STR(line.command.spec.restore, "s3://bucket/app.snap");
    CHECK_EQ(line.command.spec.remap.count, 2);
    CHECK_EQ(line.command.spec.argv.count, 0);
    char *remap = NULL;
    CHECK_EQ(run_spec_remap(&line.command.spec, &remap), 0);
    CHECK_STR(remap ? remap : "", "/,/data");
    free(remap);
    done(&line);
    RunSpec none = {0};
    CHECK_EQ(run_spec_remap(&none, &remap), 0);
    CHECK(!remap);

    CHECK_REFUSED(parse("restore", "--remap", "/a,/b", "a.snap", NULL), "without a comma");
    CHECK_REFUSED(parse("restore", NULL), "one snapshot");
    CHECK_REFUSED(parse("restore", "a.snap", "b.snap", NULL), "one snapshot");
    CHECK_REFUSED(parse("restore", "--remap", "data", "a.snap", NULL), "absolute guest path");
    // The program, its environment and its CPU are the snapshot's.
    CHECK_REFUSED(parse("restore", "--cpu", "x86-64-v2", "a.snap", NULL), "restore does not take --cpu");
    CHECK_REFUSED(parse("restore", "-e", "A=1", "a.snap", NULL), "restore does not take -e");
}

static void test_instances(void) {
    Line line = parse("exec", "-it", "-w", "/tmp", "-e", "A=1", "web", "sh", "-c", "ls", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_EXEC);
    CHECK_EQ(line.command.names.count, 1);
    CHECK_STR(line.command.names.items[0], "web");
    CHECK_EQ(line.command.spec.argv.count, 3);
    CHECK(line.command.spec.tty);
    done(&line);
    CHECK_REFUSED(parse("exec", "web", NULL), "name and a command");
    CHECK_REFUSED(parse("exec", "--name", "x", "web", "ls", NULL), "exec does not take --name");

    line = parse("snapshot", "--hold", "web", "/tmp/web.snap", NULL);
    CHECK(line.command.hold && !line.command.exit_after && !line.command.defer_sync);
    done(&line);
    line = parse("snapshot", "--hold", "--defer-sync", "web", "/tmp/web.snap", NULL);
    CHECK_EQ(line.result, 0);
    CHECK(line.command.hold && line.command.defer_sync);
    done(&line);
    CHECK_REFUSED(parse("snapshot", "--defer-sync", "web", "f", NULL), "requires --hold");
    CHECK_REFUSED(parse("snapshot", "--exit", "--defer-sync", "web", "f", NULL), "requires --hold");
    CHECK_REFUSED(parse("snapshot", "--hold", "--exit", "web", "f", NULL), "without --exit");
    CHECK_REFUSED(parse("snapshot", "--hold", "web", "tcp://a", NULL), "local file");
    line = parse("snapshot", "--exit", "web", "/tmp/web.snap", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_SNAPSHOT);
    CHECK(line.command.exit_after && !line.command.same_cpu);
    done(&line);
    line = parse("snapshot", "--same-cpu", "web", "/tmp/web.snap", NULL);
    CHECK_EQ(line.result, 0);
    CHECK(line.command.same_cpu && !line.command.exit_after);
    CHECK_STR(line.command.names.items[0], "web");
    CHECK_STR(line.command.output, "/tmp/web.snap");
    done(&line);
    CHECK_REFUSED(parse("snapshot", "web", NULL), "name and a file");
    CHECK_REFUSED(parse("snapshot", "--quit", "web", "f", NULL), "unknown option --quit");

    line = parse("volume", "web", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_VOLUME);
    CHECK_STR(line.command.names.items[0], "web");
    CHECK(!line.command.volume);
    done(&line);
    line = parse("volume", "web", "/root/.codex", "500M", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_STR(line.command.volume, "/root/.codex");
    CHECK(line.command.limit == 500ull << 20);
    done(&line);
    CHECK_REFUSED(parse("volume", NULL), "needs an instance's name");
    CHECK_REFUSED(parse("volume", "web", "/a", NULL), "a guest path and a size");
    CHECK_REFUSED(parse("volume", "web", "a", "1G", NULL), "not an absolute guest path");
    CHECK_REFUSED(parse("volume", "web", "/a", "0", NULL), "not a size");

    line = parse("wait", "web", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_WAIT);
    CHECK_STR(line.command.names.items[0], "web");
    done(&line);
    CHECK_REFUSED(parse("wait", NULL), "needs an instance's name");
    CHECK_REFUSED(parse("wait", "a", "b", NULL), "needs an instance's name");

    line = parse("stop", "a", "b", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_STOP);
    CHECK_EQ(line.command.names.count, 2);
    done(&line);
    CHECK_REFUSED(parse("stop", NULL), "needs an instance's name");
    CHECK_REFUSED(parse("stop", "-f", "a", NULL), "unknown option -f");

    line = parse("rm", "-f", "a", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_RM);
    CHECK(line.command.force);
    done(&line);

    line = parse("ps", "-a", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_PS);
    CHECK(line.command.all);
    done(&line);
    CHECK_REFUSED(parse("ps", "web", NULL), "no names");
}

static void test_compile_and_others(void) {
    Line line = parse("compile", "--rootfs", "alpine.tar", "-o", "vmia-next", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_COMPILE);
    CHECK_STR(line.command.rootfs, "alpine.tar");
    CHECK_STR(line.command.output, "vmia-next");
    CHECK(!line.command.template_path && !line.command.snapshot);
    done(&line);
    CHECK_REFUSED(parse("compile", "-o", "out", NULL), "one of --rootfs and --snapshot");
    CHECK_REFUSED(parse("compile", "--rootfs", "a", "--snapshot", "b", "-o", "out", NULL), "one of --rootfs and --snapshot");
    CHECK_REFUSED(parse("compile", "--rootfs", "a", NULL), "-o NEW_FILE");
    CHECK_REFUSED(parse("compile", "--rootfs", "a", "--rootfs", "b", "-o", "c", NULL), "given twice");

    line = parse("import", "--platform", "linux/arm64", "alpine.tar", "alpine", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_IMPORT);
    CHECK_EQ(line.command.rest.count, 4);
    done(&line);

    line = parse("--help", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_HELP);
    done(&line);

    line = parse("--version", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_VERSION);
    done(&line);
    CHECK_REFUSED(parse("--version", "extra", NULL), "takes no arguments");

    CHECK_REFUSED(parse("elfrun", NULL), "unknown command elfrun");
    // Every option the parser takes is in the usage text.
    CHECK(strstr(vmia_usage, "--insn-policy") && strstr(vmia_usage, "--same-cpu") && strstr(vmia_usage, "--env-host"));
}

static const DebugOptionInfo engine_options[] = {
    {"shadow-stats", NULL, "print the engine's counters when the process ends"},
    {"shadow-banks", "FILE", "any text"}, // for debug_option_decimal's cases below
    {"banks", "COUNT[:BYTES]", "banks of translated code, of BYTES each"},
    {"window", "linear[:GIB]|chunked[:ARENA_GIB[:SHIFT]]", "a guest window"},
    {"jit", "[N]", "a threshold, or the default"},
    {"out", "PATH", "where to write"},
    {"gdb", "PORT", "serve a debugger"},
    {"vcpus", "N", "processors"},
    {"limit", "BYTES", "bytes of translated code"},
    {"aot", "off|stats", "the code made ahead of time"},
    {"engine", "jit|threaded-only", "the engine"},
    {"tap", "X,Y", "a point"},
    {NULL, NULL, NULL},
};
static const DebugOptionInfo host_options[] = {
    {"no-seccomp", NULL, "run without the system call filter"},
    {"engine", "hv", "the host's engine"}, // a key two layers declare
    {NULL, NULL, NULL},
};
static const DebugOptionInfo *const tables[] = {engine_options, host_options, NULL};

static void test_debug_options(void) {
    CHECK(!debug_option("shadow-stats"));
    static const char *const good[] = {"shadow-stats", "shadow-banks=4", "no-seccomp", "shadow-banks=8"};
    CHECK(!debug_options_set(good, 4, tables));
    CHECK_STR(debug_option("shadow-stats"), "");
    CHECK_STR(debug_option("no-seccomp"), "");
    // The last setting of a key holds.
    CHECK_STR(debug_option("shadow-banks"), "8");
    // A key that another key starts with is another key.
    CHECK(!debug_option("shadow"));
    CHECK(!debug_option("shadow-bank"));

    // What is refused names itself, and leaves the settings as they were.
    static const char *const unknown[] = {"shadow-stats", "shadow-statz"};
    CHECK_STR(debug_options_set(unknown, 2, tables), "shadow-statz");
    static const char *const stray_value[] = {"shadow-stats=1"};
    CHECK_STR(debug_options_set(stray_value, 1, tables), "shadow-stats=1");
    static const char *const no_value[] = {"shadow-banks"};
    CHECK_STR(debug_options_set(no_value, 1, tables), "shadow-banks");
    static const char *const empty_value[] = {"shadow-banks="};
    CHECK_STR(debug_options_set(empty_value, 1, tables), "shadow-banks=");
    CHECK_STR(debug_option("shadow-banks"), "8");

    // A number: whole and decimal, within its range, or refused (--debug jit-budget=MIB).
    unsigned long long n = 7;
    CHECK_EQ(debug_option_decimal("shadow-stats", 0, 10, &n), -1); // set without a value
    CHECK_EQ(debug_option_decimal("shadow-banks", 0, 8, &n), 1);
    CHECK_EQ(n, 8);
    CHECK_EQ(debug_option_decimal("shadow-banks", 0, 7, &n), -1);
    CHECK_EQ(debug_option_decimal("shadow-banks", 9, 100, &n), -1);
    CHECK_EQ(n, 8);
    static const char *const numbers[][2] = {
        {"shadow-banks=0", "0"}, {"shadow-banks=4096", "4096"}, {"shadow-banks=0064", "64"},
        {"shadow-banks=4097", NULL}, {"shadow-banks=-1", NULL}, {"shadow-banks=+4", NULL},
        {"shadow-banks= 4", NULL}, {"shadow-banks=4 ", NULL}, {"shadow-banks=0x10", NULL},
        {"shadow-banks=4M", NULL}, {"shadow-banks=1.5", NULL},
        {"shadow-banks=18446744073709551617", NULL}, {"shadow-banks=99999999999999999999999", NULL},
    };
    for (size_t i = 0; i < sizeof numbers / sizeof numbers[0]; ++i) {
        CHECK(!debug_options_set(&numbers[i][0], 1, tables));
        n = 7;
        int got = debug_option_decimal("shadow-banks", 0, 4096, &n);
        if (numbers[i][1]) {
            CHECK_EQ(got, 1);
            CHECK_EQ(n, strtoull(numbers[i][1], NULL, 10));
        } else {
            CHECK_EQ(got, -1);
            CHECK_EQ(n, 7);
        }
    }
    static const char *const huge[] = {"shadow-banks=18446744073709551615"};
    CHECK(!debug_options_set(huge, 1, tables));
    CHECK_EQ(debug_option_decimal("shadow-banks", 0, UINT64_MAX, &n), 1);
    CHECK_EQ(n, UINT64_MAX);

    // A value its declaration says what it is of is checked as it is set (debug_options.h).
    static const char *const typed[][2] = {
        {"gdb=1", "ok"}, {"gdb=65535", "ok"}, {"gdb=1234", "ok"}, {"gdb=0", NULL}, {"gdb=65536", NULL},
        {"gdb=99999999", NULL}, {"gdb=abc", NULL}, {"gdb=0x10", NULL}, {"gdb=-1", NULL}, {"gdb= 80", NULL},
        {"vcpus=0", "ok"}, {"vcpus=18446744073709551615", "ok"}, {"vcpus=18446744073709551616", NULL},
        {"vcpus=4x", NULL}, {"vcpus=+4", NULL},
        {"limit=33554432", "ok"}, {"limit=0x2000000", "ok"}, {"limit=0X2000000", "ok"}, {"limit=0", "ok"},
        {"limit=0755", "ok"}, {"limit=08", NULL}, {"limit=0x", NULL}, {"limit=abc", NULL}, {"limit=32M", NULL},
        {"limit=-1", NULL}, {"limit=0x1ffffffffffffffff", NULL},
        {"aot=off", "ok"}, {"aot=stats", "ok"}, {"aot=bogus", NULL}, {"aot=of", NULL}, {"aot=offf", NULL},
        {"aot=off|stats", NULL}, {"aot=OFF", NULL},
        {"engine=jit", "ok"}, {"engine=threaded-only", "ok"}, {"engine=hv", "ok"}, {"engine=threaded", NULL},
        // Formats with brackets, several alternatives, a text, a value that may be left out.
        {"banks=4", "ok"}, {"banks=4:65536", "ok"}, {"banks=4:0x10000", "ok"}, {"banks=abc", NULL},
        {"banks=0x4", NULL}, {"banks=4:", NULL}, {"banks=:65536", NULL}, {"banks=4:65536:1", NULL},
        {"banks=4:6553x", NULL}, {"banks=4;65536", NULL},
        {"window=linear", "ok"}, {"window=linear:64", "ok"}, {"window=chunked", "ok"}, {"window=chunked:64", "ok"},
        {"window=chunked:64:30", "ok"}, {"window=bogus", NULL}, {"window=linear:abc", NULL},
        {"window=linear:64:30", NULL}, {"window=linear:", NULL}, {"window=linearx", NULL}, {"window=chunk", NULL},
        {"window=chunked:64:", NULL}, {"window=chunked::30", NULL}, {"window=LINEAR", NULL},
        {"window=linear|chunked", NULL}, {"window=linear[:GIB]", NULL},
        {"jit", "ok"}, {"jit=32", "ok"}, {"jit=", NULL}, {"jit=x", NULL},
        {"out=/tmp/a:b c", "ok"}, {"out", NULL}, {"out=", NULL},
        // Two numbers with a comma between them (--debug gui-tap=X,Y).
        {"tap=10,20", "ok"}, {"tap=0,0", "ok"}, {"tap=10", NULL}, {"tap=10,", NULL}, {"tap=,20", NULL},
        {"tap=10,20,30", NULL}, {"tap=10:20", NULL}, {"tap=1.5,2", NULL}, {"tap=-1,2", NULL},
    };
    for (size_t i = 0; i < sizeof typed / sizeof typed[0]; ++i) {
        const char *refused = debug_options_set(&typed[i][0], 1, tables);
        if (typed[i][1]) CHECK(!refused);
        else CHECK_STR(refused, typed[i][0]);
    }

    CHECK(!debug_options_set(NULL, 0, tables));
    CHECK(!debug_option("shadow-stats"));
    CHECK_EQ(debug_option_decimal("shadow-banks", 0, 10, &n), 0);
    CHECK_EQ(n, UINT64_MAX);
}

static void test_boot_darwin(void) {
    // Unified CLI: `boot-darwin`, `run --boot`, and `run --root DIR /sbin/launchd` all produce
    // the exact same VMIA_RUN + RunSpec.boot_darwin specification.
    Line line = parse("boot-darwin", "/tmp/macroot", "--upper", "/tmp/up", "--control", "/tmp/ctl.sock",
                      "--unsandboxed", "--record", "/tmp/boot.rec", "--record-full", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_RUN);
    CHECK(line.command.spec.boot_darwin);
    CHECK_EQ(line.command.spec.root_kind, RUN_ROOT_DIRECTORY);
    CHECK_STR(line.command.spec.root.host, "/tmp/macroot");
    CHECK_STR(line.command.spec.upper, "/tmp/up");
    CHECK_STR(line.command.spec.control_socket, "/tmp/ctl.sock");
    CHECK(line.command.spec.unsafe);
    CHECK_STR(line.command.spec.record, "/tmp/boot.rec");
    CHECK_EQ(line.command.spec.record_full, 1);
    CHECK_EQ(line.command.spec.argv.count, 1);
    if (line.command.spec.argv.count == 1) CHECK_STR(line.command.spec.argv.items[0], "/sbin/launchd");
    done(&line);

    line = parse("boot-darwin", "/tmp/macroot", "--restore", "/tmp/snap.vmia", "--lazy", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_RUN);
    CHECK(line.command.spec.boot_darwin && line.command.spec.restore_lazy);
    CHECK_STR(line.command.spec.restore, "/tmp/snap.vmia");
    CHECK_EQ(line.command.spec.argv.count, 0);
    done(&line);

    line = parse("run", "--boot", "--root", "/tmp/macroot", "--upper", "/tmp/up", NULL);
    CHECK_EQ(line.result, 0);
    CHECK(line.command.spec.boot_darwin);
    CHECK_EQ(line.command.spec.argv.count, 1);
    if (line.command.spec.argv.count == 1) CHECK_STR(line.command.spec.argv.items[0], "/sbin/launchd");
    done(&line);

    line = parse("run", "--root", "/tmp/macroot", "/sbin/launchd", NULL);
    CHECK_EQ(line.result, 0);
    CHECK(line.command.spec.boot_darwin);
    done(&line);

    // Host without boot_darwin rejects cleanly via run_spec_check.
    static const char *const no_sb[] = {"none", NULL};
    const RunHost linux_host = {.platform = "linux/arm64", .sandboxes = no_sb};
    char msg[256];
    line = parse("boot-darwin", "/tmp/macroot", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(run_spec_check(&line.command.spec, &linux_host, msg, sizeof(msg)), -1);
    CHECK(strstr(msg, "boot-darwin") != NULL);
    done(&line);

    // Unified snapshot / snapshot-darwin, exec / exec-darwin, stop / stop-darwin, inspect, trace-darwin.
    line = parse("snapshot-darwin", "/tmp/ctl.sock", "/tmp/out.vmia", "--stop", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_SNAPSHOT);
    CHECK(line.command.exit_after);
    CHECK_STR(line.command.output, "/tmp/out.vmia");
    CHECK_EQ(line.command.names.count, 1);
    if (line.command.names.count == 1) CHECK_STR(line.command.names.items[0], "/tmp/ctl.sock");
    done(&line);

    line = parse("snapshot", "--stop", "/tmp/ctl.sock", "/tmp/out.vmia", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_SNAPSHOT);
    CHECK(line.command.exit_after);
    done(&line);

    line = parse("exec-darwin", "/tmp/ctl.sock", "--user", "501:20", "/bin/echo", "hi", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_EXEC);
    CHECK_STR(line.command.spec.user, "501:20");
    CHECK(line.command.spec.interactive && line.command.spec.allow_setuid);
    CHECK_EQ(line.command.names.count, 1);
    if (line.command.names.count == 1) CHECK_STR(line.command.names.items[0], "/tmp/ctl.sock");
    CHECK_EQ(line.command.spec.argv.count, 2);
    if (line.command.spec.argv.count == 2) CHECK_STR(line.command.spec.argv.items[0], "/bin/echo");
    done(&line);

    line = parse("stop-darwin", "/tmp/ctl.sock", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_STOP);
    CHECK_EQ(line.command.names.count, 1);
    if (line.command.names.count == 1) CHECK_STR(line.command.names.items[0], "/tmp/ctl.sock");
    done(&line);

    line = parse("inspect-darwin", "--crashes", "--dir", "/tmp/diag", "WindowServer", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_INSPECT);
    CHECK_EQ(line.command.rest.count, 4);
    done(&line);

    line = parse("inspect", "--crashes", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_INSPECT);
    done(&line);

    line = parse("trace-darwin", "--help", NULL);
    CHECK_EQ(line.result, 0);
    CHECK_EQ(line.command.kind, VMIA_TRACE_DARWIN);
    done(&line);
}

int main(void) {
    test_shell();
    test_default_environment();
    test_run_image();
    test_run_root();
    test_mounts();
    test_cloudfs();
    test_settings();
    test_host();
    test_environment();
    test_restore();
    test_restore_trust();
    test_instances();
    test_compile_and_others();
    test_debug_options();
    test_boot_darwin();
    return check_result();
}
