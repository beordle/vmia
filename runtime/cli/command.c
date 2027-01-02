#include "command.h"

#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char vmia_usage[] =
    "usage: vmia [shell [OPTIONS] [--] [COMMAND [ARG...]]]\n"
    "       vmia --version\n"
    "       vmia run [OPTIONS] (IMAGE | --root DIR[:MODE]) [--] [COMMAND [ARG...]]\n"
    "       vmia exec [-i] [-t] [-w DIR] [-e NAME[=VALUE]]... [--env-host] [--user UID[:GID]] NAME COMMAND [ARG...]\n"
    "       vmia trace waits|timeline|export FILE [--pid N] [--tid N] [--kind PREFIX] [--tx N] [--json]\n"
    "       vmia trace waits FILE --chain TID [--json]\n"
    "       vmia ps [-a]\n"
    "       vmia stop NAME...\n"
    "       vmia wait NAME   until it ends, and prints why: STATUS REASON [MESSAGE]\n"
    "       vmia rm [-f] NAME...\n"
    "       vmia snapshot [--exit | --hold [--defer-sync]] [--same-cpu] [--mappable] NAME FILE\n"
    "       vmia volume NAME [GUEST SIZE]   what its cloudfs volumes take here; at most SIZE from now on\n"
    "       vmia preflight [--root DIR_OR_PACK[:MODE]] [-v HOST:GUEST[:MODE]]... FILE\n"
    "       vmia restore [OPTIONS] [--remap /GUEST]... [--yes] FILE|URL   (without --root: the pack it names)\n"
    "       vmia compile [--template FILE] (--rootfs PAYLOAD | --snapshot FILE) -o NEW_FILE\n"
    "       vmia import ARCHIVE [default]\n"
    "       vmia pull [default|alpine|OCI_REF [NAME]] [--mirror HOST]\n"
    "       vmia oci2html IMAGE -o OUT.html [--template VMIAHTML1 | --pack-only]\n"
    "       vmia images | commit | device ...\n"
    "\n"
    "Options of run and shell (restore takes those that describe the host, not the program):\n"
    "  --name NAME                 the name exec, volume, snapshot, stop and wait find the instance by\n"
    "  -i, -t, -d, --rm            standard input, a terminal, in the background, remove when it ends\n"
    "  --tty-size COLUMNSxROWS     the size of the terminal -t gives, where vmia makes it (the browser's)\n"
    "  --standby SHA256|-          wait for a grant, with - read the digest after pinning the pack\n"
    "  --handoff                   pin local pack for run or verify pinned pack on restore\n"
    "  --root DIR|PACK[:MODE]      a directory or pack as the guest's root\n"
    "  --root-source URL           where the root pack is published, kept in snapshots for restore\n"
    "  --upper DIR                 a host directory that takes what the guest changes of the root\n"
    "  -v HOST:GUEST[:MODE]        a host directory in the guest\n"
    "  -w DIR                      the guest's working directory\n"
    "  -e NAME=VALUE, -e NAME      set a variable, or pass the caller's on\n"
    "  --env-host                  start from the caller's whole environment\n"
    "  --user UID[:GID], --allow-setuid\n"
    "  --platform linux/amd64|linux/arm64\n"
    "  --cpu BASELINE|host         the CPU the guest is shown\n"
    "  --engine auto|hv|shadow|ir-jit  execution engine (default: auto)\n"
    "  --isa aarch64               x86-64 processes may run AArch64 code through /dev/vmia-isa\n"
    "  --insn-policy POLICY        what becomes of instructions that reveal the host\n"
    "  --egress direct|deny|socks5://HOST:PORT|http://HOST:PORT|wss://WISP_RELAY/\n"
    "  --dns RULES                 what becomes of the guest's DNS queries\n"
    "  -p [ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp]\n"
    "  --gui[=SETTINGS], --gpu, --audio, --serial HOST GUEST\n"
    "  --gui=host                  use macOS display services on Apple Silicon (experimental)\n"
    "  --sandbox KIND              the host's sandbox for the instance's processes\n"
    "  --boot                      boot a full Darwin rootfs (/sbin/launchd + WindowServer)\n"
    "  --control SOCKET            explicit control socket path for a booted Darwin instance\n"
    "  --vp-key-fd FD              file descriptor holding the 32-byte volume protection key\n"
    "  --unsandboxed               skip OS sandboxing (alias for --unsafe)\n"
    "  --record /PATH              create a live, bounded VMIA recording (macOS and Linux)\n"
    "  --record-full               include all syscall and HV entry/exit events\n"
    "  --record-tid TID            record only this guest TID\n"
    "  --trace[=CATEGORIES]        trace system calls and Binder: fs, net, mem, proc, sig, sync, binder\n"
    "  --debug KEY[=VALUE]         a debugging switch; --debug help lists them\n"
    "\n"
    "MODE is a list of ro, rw, immutable and cache=trust|revalidate|none, separated by commas;\n"
    "of -v also cloudfs=SIZE (as 2G): HOST keeps the files, at most SIZE of them on this machine.\n"
    "The guest starts with PATH, HOME, TERM and LANG of its own, and what -e and --env-host add.\n"
    "A COMMAND without a slash is looked for in the guest's PATH.\n"
    "\n"
    "shell runs in the default environment: the image in $VMIA_HOME/images/default (Alpine's\n"
    "minirootfs, fetched on first use, or what vmia import installed), home at /root kept in\n"
    "$VMIA_HOME/home, every other change, such as installed packages, in $VMIA_HOME/packages.\n"
    "Without a COMMAND it is a login shell.\n"
    "\n"
    "A restored program runs with your account's permissions. Before restoring a snapshot from\n"
    "another machine's URL, restore names its host and asks; --yes does not ask.\n";

// The settings a command takes.
enum {
    FOR_RUN = 1,
    FOR_RESTORE = 2,
    FOR_EXEC = 4,
    FOR_PREFLIGHT = 8,
};

typedef struct {
    const char *name; // with its dashes
    unsigned commands;
    unsigned values; // how many words it takes
    bool optional;   // the one value is optional, and only --name=VALUE gives it
} Option;

static const Option options[] = {
    {"--name", FOR_RUN | FOR_RESTORE, 1, false},
    {"-i", FOR_RUN | FOR_RESTORE | FOR_EXEC, 0, false},
    {"-t", FOR_RUN | FOR_RESTORE | FOR_EXEC, 0, false},
    {"--tty-size", FOR_RUN | FOR_RESTORE | FOR_EXEC, 1, false},
    {"-d", FOR_RUN | FOR_RESTORE, 0, false},
    {"--rm", FOR_RUN | FOR_RESTORE, 0, false},
    {"--root", FOR_RUN | FOR_RESTORE | FOR_PREFLIGHT, 1, false},
    {"--root-source", FOR_RUN | FOR_RESTORE, 1, false},
    {"--upper", FOR_RUN | FOR_RESTORE, 1, false},
    {"-v", FOR_RUN | FOR_RESTORE | FOR_PREFLIGHT, 1, false},
    {"-w", FOR_RUN | FOR_EXEC, 1, false},
    {"-e", FOR_RUN | FOR_EXEC, 1, false},
    {"--env-host", FOR_RUN | FOR_EXEC, 0, false},
    {"--user", FOR_RUN | FOR_RESTORE | FOR_EXEC, 1, false},
    {"--allow-setuid", FOR_RUN, 0, false},
    {"--platform", FOR_RUN, 1, false},
    {"--cpu", FOR_RUN, 1, false},
    {"--engine", FOR_RUN | FOR_RESTORE, 1, false},
    {"--isa", FOR_RUN, 1, false},
    {"--insn-policy", FOR_RUN | FOR_RESTORE, 1, false},
    {"--egress", FOR_RUN | FOR_RESTORE, 1, false},
    {"--dns", FOR_RUN | FOR_RESTORE, 1, false},
    {"-p", FOR_RUN | FOR_RESTORE, 1, false},
    {"--gui", FOR_RUN | FOR_RESTORE, 1, true},
    {"--gpu", FOR_RUN | FOR_RESTORE, 0, false},
    {"--no-gpu", FOR_RUN | FOR_RESTORE, 0, false},
    {"--audio", FOR_RUN | FOR_RESTORE, 0, false},
    {"--serial", FOR_RUN | FOR_RESTORE, 2, false},
    {"--sandbox", FOR_RUN | FOR_RESTORE, 1, false},
    {"--unsafe", FOR_RUN | FOR_RESTORE, 0, false},
    {"--unsandboxed", FOR_RUN | FOR_RESTORE, 0, false},
    {"--boot", FOR_RUN, 0, false},
    {"--control", FOR_RUN | FOR_RESTORE, 1, false},
    {"--vp-key-fd", FOR_RUN | FOR_RESTORE, 1, false},
    {"--restore", FOR_RUN, 1, false},
    {"--record", FOR_RUN | FOR_RESTORE, 1, false},
    {"--record-full", FOR_RUN | FOR_RESTORE, 0, false},
    {"--record-tid", FOR_RUN | FOR_RESTORE, 1, false},
    {"--trace", FOR_RUN | FOR_RESTORE, 1, true},
    {"--debug", FOR_RUN | FOR_RESTORE, 1, false},
    {"--remap", FOR_RESTORE, 1, false},
    {"--standby", FOR_RESTORE, 1, false},
    {"--handoff", FOR_RUN | FOR_RESTORE, 0, false},
    {"--lazy", FOR_RUN | FOR_RESTORE, 0, false},
    {"--eager", FOR_RESTORE, 0, false},
    {"--yes", FOR_RESTORE, 0, false},
};

typedef struct {
    char *error;
    size_t error_size;
} Report;

static int wrong(const Report *report, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(report->error, report->error_size, format, arguments);
    va_end(arguments);
    return -1;
}

static int no_memory(const Report *report) { return wrong(report, "out of memory"); }

// A size such as 512M or 2G (K, M, G, T, of 1024), `length` characters: 0 when it is none.
static uint64_t take_size(const char *text, size_t length) {
    static const char units[] = "KMGT";
    uint64_t size = 0;
    size_t digits = strspn(text, "0123456789");
    if (!digits || digits > 9 || digits > length || length > digits + 1) return 0;
    for (size_t i = 0; i < digits; ++i) size = size * 10 + (uint64_t)(text[i] - '0');
    const char *unit = length > digits ? strchr(units, text[digits]) : NULL;
    if (length > digits && !unit) return 0;
    return unit ? size << (10 * (unit - units + 1)) : size;
}

// Takes a mount's mode, a list such as "ro,cache=none". Returns 1 when every word of it is one, 0
// when one is not, and -1 when the words contradict each other.
static int take_mode(char *mode, RunMount *mount) {
    RunMount result = *mount;
    if (!*mode) return 0;
    for (char *word = mode, *next; word; word = next) {
        next = strchr(word, ',');
        size_t length = next ? (size_t)(next++ - word) : strlen(word);
        if (length == 2 && !memcmp(word, "ro", 2)) result.read_only = true;
        else if (length == 2 && !memcmp(word, "rw", 2)) result.read_only = false;
        else if (length == 9 && !memcmp(word, "immutable", 9)) result.immutable = true;
        else if (length == 11 && !memcmp(word, "cache=trust", 11)) result.cache = RUN_CACHE_TRUST;
        else if (length == 16 && !memcmp(word, "cache=revalidate", 16)) result.cache = RUN_CACHE_REVALIDATE;
        else if (length == 10 && !memcmp(word, "cache=none", 10)) result.cache = RUN_CACHE_NONE;
        else if (length > 8 && !memcmp(word, "cloudfs=", 8)) {
            if (!(result.cloudfs = take_size(word + 8, length - 8))) return 0;
        } else return 0;
    }
    if (result.immutable) {
        if (result.cache != RUN_CACHE_DEFAULT) return -1;
        result.read_only = true;
    }
    *mount = result;
    return 1;
}

// Cuts "HOST[:MODE]" (the root) or "HOST:GUEST[:MODE]" in place. A host path may hold colons, as
// a Windows drive does: the mode is what follows the last colon when it reads as one, and the
// guest path starts at the last colon that a slash follows.
static int take_mount(const Report *report, const char *option, char *text, bool with_guest, RunMount *mount) {
    *mount = (RunMount){.host = text, .guest = "/"};
    char *colon = strrchr(text, ':');
    int mode = colon ? take_mode(colon + 1, mount) : 0;
    if (mode > 0 && mount->cloudfs && !with_guest) return wrong(report, "%s: cloudfs= is for -v", option);
    if (mode < 0) return wrong(report, "%s: immutable keeps every name, and takes no cache policy", option);
    if (mode) *colon = 0;
    if (with_guest) {
        char *guest = NULL;
        for (char *at = text; (at = strstr(at, ":/")); ++at) guest = at;
        if (!guest) return wrong(report, "%s: expected HOST:GUEST[:MODE] with an absolute guest path", option);
        *guest = 0;
        mount->guest = guest + 1;
        // What follows the guest path can only be a mode.
        const char *rest = strchr(mount->guest, ':');
        if (rest) return wrong(report, "%s: unknown mode %s", option, rest + 1);
    }
    if (!*mount->host) return wrong(report, "%s: the host directory is empty", option);
    return 0;
}

// Applies one setting to the specification. `values` are its words.
static int apply(const Report *report, const Option *option, char **values, RunSpec *spec, VmiaCommand *command) {
    const char *name = option->name, *value = values[0];
    int failed = 0;
    if (!strcmp(name, "--name")) {
        if (!*value || strchr(value, '/') || strchr(value, '\\') || value[0] == '.')
            return wrong(report, "--name: a name is one word without slashes, and does not start with a dot");
        spec->name = value;
    } else if (!strcmp(name, "-i")) spec->interactive = true;
    else if (!strcmp(name, "-t")) spec->tty = true;
    else if (!strcmp(name, "--tty-size")) {
        unsigned cols, rows;
        char end;
        if (sscanf(value, "%ux%u%c", &cols, &rows, &end) != 2 || !cols || !rows || cols > 65535 || rows > 65535)
            return wrong(report, "--tty-size: expected COLUMNSxROWS, such as 80x24");
        spec->tty_cols = cols, spec->tty_rows = rows;
    }
    else if (!strcmp(name, "-d")) spec->detach = true;
    else if (!strcmp(name, "--rm")) spec->remove = true;
    else if (!strcmp(name, "--root")) {
        if (command->kind == VMIA_PREFLIGHT && spec->root.host) return wrong(report, "duplicate --root");
        if (take_mount(report, name, values[0], false, &spec->root)) return -1;
        spec->root_kind = RUN_ROOT_DIRECTORY;
    } else if (!strcmp(name, "--root-source")) {
        if (strncmp(value, "https://", 8) && strncmp(value, "http://", 7))
            return wrong(report, "--root-source takes an http:// or https:// URL");
        for (const char *c = value; *c; ++c)
            if (*c <= ' ' || *c > '~') return wrong(report, "--root-source: a URL is printable ASCII without spaces");
        if (strlen(value) >= 1024) return wrong(report, "--root-source: the URL is too long");
        spec->root_source = value;
    } else if (!strcmp(name, "--upper")) spec->upper = value;
    else if (!strcmp(name, "-v")) {
        RunMount mount;
        if (take_mount(report, name, values[0], true, &mount)) return -1;
        failed = run_spec_add_mount(spec, &mount);
    } else if (!strcmp(name, "-w")) spec->cwd = value;
    else if (!strcmp(name, "-e")) {
        if (!*value || *value == '=') return wrong(report, "-e: expected NAME or NAME=VALUE");
        failed = run_strings_add(&spec->env, value);
    } else if (!strcmp(name, "--env-host")) spec->env_host = true;
    else if (!strcmp(name, "--user")) spec->user = value;
    else if (!strcmp(name, "--allow-setuid")) spec->allow_setuid = true;
    else if (!strcmp(name, "--platform")) {
        if (strcmp(value, "linux/amd64") && strcmp(value, "linux/arm64"))
            return wrong(report, "--platform must be linux/amd64 or linux/arm64");
        spec->platform = value;
    } else if (!strcmp(name, "--cpu")) spec->cpu = value;
    else if (!strcmp(name, "--engine")) {
        if (strcmp(value, "auto") && strcmp(value, "hv") && strcmp(value, "shadow") && strcmp(value, "ir-jit"))
            return wrong(report, "--engine must be auto, hv, shadow, or ir-jit");
        spec->engine = value;
    } else if (!strcmp(name, "--isa")) {
        if (strcmp(value, "aarch64")) return wrong(report, "--isa must be aarch64");
        spec->isa = value;
    }
    else if (!strcmp(name, "--insn-policy")) spec->insn_policy = value;
    else if (!strcmp(name, "--egress")) spec->egress = value;
    else if (!strcmp(name, "--dns")) spec->dns = value;
    else if (!strcmp(name, "-p")) failed = run_strings_add(&spec->publish, value);
    else if (!strcmp(name, "--gui")) spec->gui = value ? value : "";
    else if (!strcmp(name, "--gpu")) spec->gpu = RUN_GPU_ON;
    else if (!strcmp(name, "--no-gpu")) spec->gpu = RUN_GPU_OFF;
    else if (!strcmp(name, "--audio")) spec->audio = true;
    else if (!strcmp(name, "--serial")) failed = run_spec_add_serial(spec, &(RunSerial){values[0], values[1]});
    else if (!strcmp(name, "--sandbox")) spec->sandbox = value;
    else if (!strcmp(name, "--unsafe") || !strcmp(name, "--unsandboxed")) spec->unsafe = true;
    else if (!strcmp(name, "--boot")) spec->boot_darwin = true;
    else if (!strcmp(name, "--control")) spec->control_socket = value;
    else if (!strcmp(name, "--vp-key-fd")) {
        char *end;
        long fd = strtol(value, &end, 10);
        if (spec->vp_key_fd || !*value || *end || fd < 3 || fd > 2147483647)
            return wrong(report, "--vp-key-fd: expected a file descriptor >= 3");
        spec->vp_key_fd = (int)fd;
    } else if (!strcmp(name, "--restore")) spec->restore = value;
    else if (!strcmp(name, "--record")) {
        if (*value != '/') return wrong(report, "--record needs an absolute path");
        spec->record = value;
    } else if (!strcmp(name, "--record-full")) spec->record_full = 1;
    else if (!strcmp(name, "--record-tid")) {
        char *end;
        long tid = strtol(value, &end, 10);
        if (*end || tid <= 0 || tid > 2147483647) return wrong(report, "invalid recording TID");
        spec->record_tid = (unsigned)tid;
    }
    else if (!strcmp(name, "--trace")) spec->trace = value ? value : "";
    else if (!strcmp(name, "--debug")) {
        if (!strcmp(value, "help")) command->debug_help = true;
        else failed = run_strings_add(&spec->debug, value);
    } else if (!strcmp(name, "--remap")) {
        // A snapshot's restore takes them as one list with commas between (run_spec_remap).
        if (*value != '/' || strchr(value, ',')) return wrong(report, "--remap: expected an absolute guest path without a comma");
        failed = run_strings_add(&spec->remap, value);
    } else if (!strcmp(name, "--handoff")) spec->handoff = true;
    else if (!strcmp(name, "--standby")) {
        if (strcmp(value, "-") && (strlen(value) != 64 || strspn(value, "0123456789abcdef") != 64))
            return wrong(report, "--standby requires a lowercase snapshot SHA-256");
        spec->standby = value;
    }
    else if (!strcmp(name, "--lazy")) spec->restore_lazy = true;
    else if (!strcmp(name, "--eager")) spec->restore_lazy = false;
    else if (!strcmp(name, "--yes")) command->yes = true;
    return failed ? no_memory(report) : 0;
}

static const Option *find_option(const char *name, size_t length) {
    for (size_t i = 0; i < sizeof(options) / sizeof(*options); ++i)
        if (strlen(options[i].name) == length && !memcmp(options[i].name, name, length)) return &options[i];
    return NULL;
}

// Takes the settings at argv[*at] and after, up to the first word that is not one or to "--",
// which it passes. `what` names the command in messages.
static int take_options(const Report *report, const char *what, unsigned commands, int argc, char **argv, int *at,
                        VmiaCommand *command) {
    RunSpec *spec = &command->spec;
    while (*at < argc) {
        char *word = argv[*at];
        if (!strcmp(word, "--")) {
            ++*at;
            return 0;
        }
        if (word[0] != '-' || !word[1]) return 0;
        ++*at;
        // Several flags behind one dash, as in -it.
        if (word[1] != '-' && word[2]) {
            for (const char *flag = word + 1; *flag; ++flag) {
                char name[3] = {'-', *flag, 0};
                const Option *option = find_option(name, 2);
                if (!option || !(option->commands & commands) || option->values)
                    return wrong(report, "%s: %s is not a group of flags", what, word);
                if (apply(report, option, (char *[]){NULL, NULL}, spec, command)) return -1;
            }
            continue;
        }
        char *equals = word[1] == '-' ? strchr(word, '=') : NULL;
        const Option *option = find_option(word, equals ? (size_t)(equals - word) : strlen(word));
        if (!option || !(option->commands & commands)) {
            if (equals) *equals = 0;
            return wrong(report, option ? "%s does not take %s" : "%s: unknown option %s", what, word);
        }
        char *values[2] = {NULL, NULL};
        if (equals) {
            if (option->values != 1) return wrong(report, "%s takes %s", option->name, option->values ? "two words" : "no value");
            values[0] = equals + 1;
        } else if (!option->optional) {
            assert(option->values <= 2); // the table's options take no more than two words
            for (unsigned i = 0; i < option->values; ++i) {
                if (*at >= argc) return wrong(report, "%s needs %s", option->name, option->values == 1 ? "a value" : "two values");
                values[i] = argv[(*at)++];
            }
        }
        if (apply(report, option, values, spec, command)) return -1;
    }
    return 0;
}

static int take_rest(const Report *report, int argc, char **argv, int at, RunStrings *strings) {
    for (; at < argc; ++at)
        if (run_strings_add(strings, argv[at])) return no_memory(report);
    return 0;
}

static int parse_run(const Report *report, bool shell, int argc, char **argv, int at, VmiaCommand *command) {
    const char *what = shell ? "shell" : "run";
    command->kind = VMIA_RUN;
    command->shell = shell;
    command->spec.root_kind = RUN_ROOT_IMAGE;
    if (take_options(report, what, FOR_RUN, argc, argv, &at, command)) return -1;
    RunSpec *spec = &command->spec;
    if (command->debug_help) return 0;
    if (shell) {
        if (spec->root_kind != RUN_ROOT_IMAGE || spec->upper)
            return wrong(report, "shell runs in the default environment: use run with --root and --upper");
    } else if (spec->root_kind == RUN_ROOT_IMAGE) {
        // The image is the first word after the settings.
        if (at >= argc) return wrong(report, "run needs an image or --root DIR");
        spec->image = argv[at++];
        if (at < argc && !strcmp(argv[at], "--")) ++at;
    }
    if (spec->upper && spec->root_kind != RUN_ROOT_DIRECTORY) return wrong(report, "--upper goes with --root");
    if (spec->tty && spec->detach) return wrong(report, "-t and -d do not go together");
    if (take_rest(report, argc, argv, at, &spec->argv)) return -1;
    if (spec->argv.count > 0 && !strcmp(spec->argv.items[0], "/sbin/launchd")) spec->boot_darwin = true;
    if (spec->boot_darwin && !spec->restore && !spec->argv.count) {
        if (run_strings_add(&spec->argv, "/sbin/launchd")) return no_memory(report);
    }
    return 0;
}

static int parse_boot_darwin(const Report *report, int argc, char **argv, int at, VmiaCommand *command) {
    command->kind = VMIA_RUN;
    RunSpec *spec = &command->spec;
    spec->boot_darwin = true;
    const char *rootfs = NULL;
    for (int i = at; i < argc; ++i) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            command->kind = VMIA_HELP;
            return 0;
        } else if (!strcmp(argv[i], "--control") && i + 1 < argc) {
            spec->control_socket = argv[++i];
        } else if (!strcmp(argv[i], "--vp-key-fd") && i + 1 < argc) {
            char *end;
            long fd = strtol(argv[++i], &end, 10);
            if (spec->vp_key_fd || !*argv[i] || *end || fd < 3 || fd > 2147483647)
                return wrong(report, "boot-darwin: --vp-key-fd needs a file descriptor >= 3");
            spec->vp_key_fd = (int)fd;
        } else if (!strcmp(argv[i], "--record") && i + 1 < argc) {
            spec->record = argv[++i];
            if (spec->record[0] != '/') return wrong(report, "--record needs an absolute path");
        } else if (!strcmp(argv[i], "--record-full")) {
            spec->record_full = 1;
        } else if (!strcmp(argv[i], "--upper") && i + 1 < argc) {
            spec->upper = argv[++i];
        } else if (!strcmp(argv[i], "--restore") && i + 1 < argc) {
            spec->restore = argv[++i];
        } else if (!strcmp(argv[i], "--lazy")) {
            spec->restore_lazy = true;
        } else if (!strcmp(argv[i], "--unsandboxed") || !strcmp(argv[i], "--unsafe")) {
            spec->unsafe = true;
        } else if (!rootfs && argv[i][0] != '-') {
            rootfs = argv[i];
        } else {
            return wrong(report, "boot-darwin: unexpected argument '%s'", argv[i]);
        }
    }
    if (!rootfs)
        return wrong(report, "usage: vmia boot-darwin ROOTFS [--vp-key-fd FD] [--record /PATH] [--record-full] [--upper DIR] [--control SOCKET] [--unsandboxed] [--restore SNAP.vmia [--lazy]]");
    if (take_mount(report, "--root", (char *)rootfs, false, &spec->root)) return -1;
    spec->root_kind = RUN_ROOT_DIRECTORY;
    if (!spec->restore && run_strings_add(&spec->argv, "/sbin/launchd")) return no_memory(report);
    return 0;
}

static int parse_restore(const Report *report, int argc, char **argv, int at, VmiaCommand *command) {
    command->kind = VMIA_RESTORE;
    if (take_options(report, "restore", FOR_RESTORE, argc, argv, &at, command)) return -1;
    if (command->debug_help) return 0;
    if (argc - at != 1) return wrong(report, "restore needs one snapshot");
    command->spec.restore = argv[at];
    return 0;
}

static int parse_exec(const Report *report, int argc, char **argv, int at, VmiaCommand *command) {
    command->kind = VMIA_EXEC;
    if (take_options(report, "exec", FOR_EXEC, argc, argv, &at, command)) return -1;
    if (argc - at < 2) return wrong(report, "exec needs an instance's name and a command");
    if (run_strings_add(&command->names, argv[at++])) return no_memory(report);
    return take_rest(report, argc, argv, at, &command->spec.argv);
}

// Takes the flags of `flags`, each "-x" or "--word", that start the arguments; *found gets one
// bit per flag seen.
static int take_flags(const Report *report, const char *what, const char *const *flags, int argc, char **argv, int *at,
                      unsigned *found) {
    *found = 0;
    for (; *at < argc && argv[*at][0] == '-' && argv[*at][1]; ++*at) {
        if (!strcmp(argv[*at], "--")) {
            ++*at;
            break;
        }
        unsigned i = 0;
        while (flags[i] && strcmp(flags[i], argv[*at])) ++i;
        if (!flags[i]) return wrong(report, "%s: unknown option %s", what, argv[*at]);
        *found |= 1u << i;
    }
    return 0;
}

static int parse_compile(const Report *report, int argc, char **argv, int at, VmiaCommand *command) {
    command->kind = VMIA_COMPILE;
    for (; at < argc; at += 2) {
        const char **into = !strcmp(argv[at], "--template") ? &command->template_path
                          : !strcmp(argv[at], "--rootfs")   ? &command->rootfs
                          : !strcmp(argv[at], "--snapshot") ? &command->snapshot
                          : !strcmp(argv[at], "-o")         ? &command->output
                                                            : NULL;
        if (!into) return wrong(report, "compile: unknown option %s", argv[at]);
        if (at + 1 >= argc) return wrong(report, "%s needs a value", argv[at]);
        if (*into) return wrong(report, "compile: %s is given twice", argv[at]);
        *into = argv[at + 1];
    }
    if (!command->rootfs == !command->snapshot) return wrong(report, "compile needs one of --rootfs and --snapshot");
    if (!command->output) return wrong(report, "compile needs -o NEW_FILE");
    return 0;
}

int vmia_command_parse(int argc, char **argv, VmiaCommand *command, char *error, size_t error_size) {
    Report report = {error, error_size};
    *command = (VmiaCommand){0};
    if (error_size) *error = 0;
    if (argc < 2) return parse_run(&report, true, argc, argv, argc, command);
    const char *word = argv[1];
    unsigned found;
    if (!strcmp(word, "help") || !strcmp(word, "-h") || !strcmp(word, "--help")) {
        command->kind = VMIA_HELP;
        return 0;
    }
    if (!strcmp(word, "--version")) {
        command->kind = VMIA_VERSION;
        return argc == 2 ? 0 : wrong(&report, "--version takes no arguments");
    }
    if (!strcmp(word, "shell")) return parse_run(&report, true, argc, argv, 2, command);
    if (!strcmp(word, "run")) return parse_run(&report, false, argc, argv, 2, command);
    if (!strcmp(word, "boot-darwin")) return parse_boot_darwin(&report, argc, argv, 2, command);
    if (!strcmp(word, "preflight")) {
        int at = 2;
        command->kind = VMIA_PREFLIGHT;
        if (take_options(&report, word, FOR_PREFLIGHT, argc, argv, &at, command)) return -1;
        if (argc - at != 1) return wrong(&report, "preflight needs one snapshot");
        command->snapshot = argv[at];
        return 0;
    }
    if (!strcmp(word, "restore")) return parse_restore(&report, argc, argv, 2, command);
    if (!strcmp(word, "exec")) return parse_exec(&report, argc, argv, 2, command);
    if (!strcmp(word, "exec-darwin")) {
        if (argc >= 3 && (!strcmp(argv[2], "-h") || !strcmp(argv[2], "--help"))) {
            command->kind = VMIA_HELP;
            return 0;
        }
        if (argc < 4) return wrong(&report, "usage: vmia exec-darwin CONTROL_SOCKET [--user UID:GID] COMMAND [ARGS...]");
        command->kind = VMIA_EXEC;
        if (run_strings_add(&command->names, argv[2])) return no_memory(&report);
        int cmd_idx = 3;
        command->spec.user = "0:0";
        if (cmd_idx + 1 < argc && !strcmp(argv[cmd_idx], "--user")) {
            command->spec.user = argv[cmd_idx + 1];
            cmd_idx += 2;
        }
        if (cmd_idx >= argc) return wrong(&report, "usage: vmia exec-darwin CONTROL_SOCKET [--user UID:GID] COMMAND [ARGS...]");
        command->spec.interactive = true;
        command->spec.allow_setuid = true;
        command->spec.gpu = RUN_GPU_OFF;
        command->spec.audio = true;
        command->spec.boot_darwin = true;
        return take_rest(&report, argc, argv, cmd_idx, &command->spec.argv);
    }
    if (!strcmp(word, "compile")) return parse_compile(&report, argc, argv, 2, command);
    int at = 2;
    if (!strcmp(word, "ps")) {
        command->kind = VMIA_PS;
        if (take_flags(&report, word, (const char *[]){"-a", NULL}, argc, argv, &at, &found)) return -1;
        command->all = found & 1;
        return at == argc ? 0 : wrong(&report, "ps takes no names");
    }
    if (!strcmp(word, "stop") || !strcmp(word, "stop-darwin") || !strcmp(word, "rm")) {
        command->kind = word[0] == 's' ? VMIA_STOP : VMIA_RM;
        if (!strcmp(word, "stop-darwin")) {
            if (argc != 3) return wrong(&report, "usage: vmia stop-darwin CONTROL_SOCKET");
            return run_strings_add(&command->names, argv[2]) ? no_memory(&report) : 0;
        }
        if (take_flags(&report, word, (const char *[]){word[0] == 'r' ? "-f" : NULL, NULL}, argc, argv, &at, &found))
            return -1;
        command->force = found & 1;
        if (at == argc) return wrong(&report, "%s needs an instance's name", word);
        return take_rest(&report, argc, argv, at, &command->names);
    }
    if (!strcmp(word, "wait")) {
        command->kind = VMIA_WAIT;
        if (take_flags(&report, word, (const char *[]){NULL}, argc, argv, &at, &found)) return -1;
        if (argc - at != 1) return wrong(&report, "wait needs an instance's name");
        return run_strings_add(&command->names, argv[at]) ? no_memory(&report) : 0;
    }
    if (!strcmp(word, "volume")) {
        command->kind = VMIA_VOLUME;
        if (take_flags(&report, word, (const char *[]){NULL}, argc, argv, &at, &found)) return -1;
        if (argc - at != 1 && argc - at != 3)
            return wrong(&report, "volume needs an instance's name, and to set a limit a guest path and a size");
        if (argc - at == 3) {
            command->volume = argv[at + 1];
            if (*command->volume != '/' || strchr(command->volume, '\n'))
                return wrong(&report, "volume: %s is not an absolute guest path", command->volume);
            if (!(command->limit = take_size(argv[at + 2], strlen(argv[at + 2]))))
                return wrong(&report, "volume: %s is not a size, as 512M or 2G", argv[at + 2]);
        }
        return run_strings_add(&command->names, argv[at]) ? no_memory(&report) : 0;
    }
    if (!strcmp(word, "snapshot-darwin")) {
        command->kind = VMIA_SNAPSHOT;
        const char *control = NULL, *output = NULL;
        for (int i = 2; i < argc; ++i) {
            if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
                command->kind = VMIA_HELP;
                return 0;
            } else if (!strcmp(argv[i], "--stop") || !strcmp(argv[i], "--exit")) {
                command->exit_after = true;
            } else if (!control && argv[i][0] != '-') {
                control = argv[i];
            } else if (!output && argv[i][0] != '-') {
                output = argv[i];
            } else {
                return wrong(&report, "snapshot-darwin: unexpected argument '%s'", argv[i]);
            }
        }
        if (!control || !output) return wrong(&report, "usage: vmia snapshot-darwin CONTROL_SOCKET OUTPUT.vmia [--stop]");
        command->output = output;
        return run_strings_add(&command->names, control) ? no_memory(&report) : 0;
    }
    if (!strcmp(word, "snapshot")) {
        command->kind = VMIA_SNAPSHOT;
        const char *flags[] = {"--exit", "--same-cpu", "--hold", "--defer-sync", "--stop", "--mappable", NULL};
        if (take_flags(&report, word, flags, argc, argv, &at, &found)) return -1;
        command->mappable = found & 32;
        command->exit_after = (found & 1) || (found & 16);
        command->same_cpu = found & 2;
        if (argc - at != 2) return wrong(&report, "snapshot needs an instance's name and a file");
        command->hold = found & 4;
        command->defer_sync = found & 8;
        if (command->defer_sync && !command->hold) return wrong(&report, "--defer-sync requires --hold");
        if (command->mappable && (command->hold || strstr(argv[at + 1], "://")))
            return wrong(&report, "--mappable writes a local file, without --hold");
        if (command->hold && (command->exit_after || command->same_cpu || strstr(argv[at + 1], "://")))
            return wrong(&report, "--hold requires a portable snapshot to a local file without --exit");
        command->output = argv[at + 1];
        return run_strings_add(&command->names, argv[at]) ? no_memory(&report) : 0;
    }
    static const struct {
        const char *word;
        VmiaCommandKind kind;
    } passed[] = {{"images", VMIA_IMAGES}, {"pull", VMIA_PULL}, {"import", VMIA_IMPORT},
                  {"oci2html", VMIA_OCI2HTML}, {"commit", VMIA_COMMIT}, {"device", VMIA_DEVICE},
                  {"inspect", VMIA_INSPECT}, {"inspect-darwin", VMIA_INSPECT},
                  {"trace-darwin", VMIA_TRACE_DARWIN}};
    for (size_t i = 0; i < sizeof(passed) / sizeof(*passed); ++i)
        if (!strcmp(word, passed[i].word)) {
            command->kind = passed[i].kind;
            return take_rest(&report, argc, argv, 2, &command->rest);
        }
    return wrong(&report, "unknown command %s", word);
}

void vmia_command_free(VmiaCommand *command) {
    run_spec_free(&command->spec);
    free(command->names.items);
    free(command->rest.items);
    *command = (VmiaCommand){0};
}

bool vmia_restore_remote_host(const char *snapshot, char *host, size_t size) {
    const char *scheme = snapshot ? strstr(snapshot, "://") : NULL;
    if (!scheme || scheme == snapshot) return false;
    for (const char *c = snapshot; c < scheme; ++c)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '+' ||
              *c == '-' || *c == '.'))
            return false;
    // The authority: up to the path, the query or the fragment; then without user information
    // and port.
    const char *start = scheme + 3, *end = start + strcspn(start, "/?#");
    for (const char *at = start; at < end; ++at)
        if (*at == '@') start = at + 1;
    const char *name = start, *name_end;
    if (*name == '[') {
        name_end = memchr(name, ']', (size_t)(end - name));
        name_end = name_end ? name_end + 1 : end;
    } else {
        name_end = memchr(name, ':', (size_t)(end - name));
        if (!name_end) name_end = end;
    }
    size_t length = (size_t)(name_end - name);
    char lower[256];
    if (length >= sizeof(lower)) length = sizeof(lower) - 1;
    for (size_t i = 0; i < length; ++i)
        lower[i] = (char)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] - 'A' + 'a' : name[i]);
    lower[length] = 0;
    if (size) snprintf(host, size, "%s", length ? lower : "(no host)");
    if (!strcmp(lower, "localhost") || !strcmp(lower, "[::1]")) return false;
    // 127.0.0.0/8, written as four decimal numbers.
    unsigned a, b, c, d;
    char rest;
    if (sscanf(lower, "%u.%u.%u.%u%c", &a, &b, &c, &d, &rest) == 4 && a == 127 && b < 256 && c < 256 && d < 256 &&
        strspn(lower, "0123456789.") == length)
        return false;
    return true;
}
