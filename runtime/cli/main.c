// vmia: the one command (refactor/31-cli.md). The command line's syntax is cli/command.h's; what
// a host does for it is core/instance/launch.h's, which each program that is `vmia` links one
// implementation of. This file is what lies between: it reads VMIA_HOME, the one environment
// variable the runtime has, and carries out the commands.

#include "command.h"
#include "trace.h"
#include "preflight.h"
#include "environment.h"
#include "oci.h"
#include "restore_root.h"

#include "core/instance/control.h"
#include "core/instance/launch.h"
#include "core/host_sync.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { EXIT_USAGE = 2 };

#ifndef VMIA_BUILD_VERSION
#define VMIA_BUILD_VERSION "dev"
#endif
#ifndef VMIA_BUILD_COMMIT
#define VMIA_BUILD_COMMIT "unknown"
#endif

// Where this user's instances keep their state: VMIA_HOME, or the host's place for it.
static const char *state_directory(char *buffer, size_t size) {
    const char *home = getenv("VMIA_HOME");
    if (home && *home) return home;
    const char *found = instance_default_state_dir(buffer, size);
    if (!found) fputs("vmia: set VMIA_HOME to a directory for vmia's state\n", stderr);
    return found;
}

// Sends one command to each instance of `names`. The worst of their results.
static int request_each(const char *state_dir, const RunStrings *names, const char *command, const char *file) {
    int worst = 0;
    for (size_t i = 0; i < names->count; ++i) {
        char message[CONTROL_MESSAGE_BYTES + 64];
        int result = instance_request(state_dir, names->items[i], command, file, message, sizeof(message));
        if (result) fprintf(stderr, "vmia: %s%s\n", file && result == CONTROL_REJECTED ? "no snapshot: " : "", message);
        if (result > worst) worst = result;
    }
    return worst;
}

static void print_listed(void *context, const InstanceListed *listed) {
    int *count = context;
    if (!(*count)++) printf("%-24s %s\n", "NAME", "PID");
    printf("%-24s %ld\n", listed->name, listed->pid);
}

// What -d needs of the command line: a name to find the instance by (one of its own, "vmia-" and
// 12 hex digits, when --name gives none) and the file its output goes to, $VMIA_HOME/logs/NAME.log.
static int detach_paths(RunSpec *spec, const char *state_dir) {
    static char name[32], log[4096 + 64];
    if (!spec->name) spec->name = instance_detached_name();
    if (!spec->name) {
        unsigned char bytes[6];
        if (host_random_bytes(bytes, sizeof(bytes))) {
            fputs("vmia: -d: no random bytes for the instance's name: give it --name\n", stderr);
            return INSTANCE_FAILED;
        }
        int used = snprintf(name, sizeof(name), "vmia-");
        for (size_t i = 0; i < sizeof(bytes); ++i) used += snprintf(name + used, sizeof(name) - used, "%02x", bytes[i]);
        spec->name = name;
    }
    if (snprintf(log, sizeof(log), "%s/logs", state_dir) >= (int)sizeof(log) || instance_make_directory(log))
        return INSTANCE_FAILED;
    if (snprintf(log, sizeof(log), "%s/logs/%s.log", state_dir, spec->name) >= (int)sizeof(log)) {
        fputs("vmia: -d: the log's path is too long\n", stderr);
        return INSTANCE_FAILED;
    }
    spec->log = log;
    return 0;
}

// Starts the instance of `spec`, if this host can (run_spec_check): the command line is right
// either way, so what the host cannot take is the instance's failure, not a usage error.
static int start(RunSpec *spec, const char *state_dir) {
    char message[256];
    if (!spec->record && (spec->record_full || spec->record_tid)) {
        fputs("vmia: recording options require --record /PATH\n", stderr);
        return EXIT_USAGE;
    }
#if !defined(__APPLE__) && !defined(__linux__)
    if (spec->record) {
        fputs("vmia: this host does not support recording\n", stderr);
        return INSTANCE_FAILED;
    }
#endif
    spec->state_dir = state_dir;
    // --root names a directory, a local rootfs pack file, or an http(s):// rootfs pack URL.
    if (spec->root_kind == RUN_ROOT_DIRECTORY &&
        (!strncmp(spec->root.host, "http://", 7) || !strncmp(spec->root.host, "https://", 8) ||
         instance_path_kind(spec->root.host) == INSTANCE_PATH_FILE))
        spec->root_kind = RUN_ROOT_PACK;
    if (spec->root_kind == RUN_ROOT_PACK && !spec->root_source &&
        (!strncmp(spec->root.host, "http://", 7) || !strncmp(spec->root.host, "https://", 8)))
        spec->root_source = spec->root.host;
    if (run_spec_check(spec, &instance_host, message, sizeof(message))) {
        fprintf(stderr, "vmia: %s\n", message);
        return INSTANCE_FAILED;
    }
    const char *unknown = debug_options_set(spec->debug.items, spec->debug.count, instance_debug_options);
    if (unknown) {
        fprintf(stderr, "vmia: --debug %s: no such switch, or its value is missing, not wanted or not one it takes (--debug help lists them)\n",
                unknown);
        return EXIT_USAGE; // a command line vmia does not understand, whichever layer reads the switch
    }
    if (spec->detach && detach_paths(spec, state_dir)) return INSTANCE_FAILED;
    return instance_run(spec);
}

// A snapshot from another machine's URL runs its program with the caller's permissions, outside
// any sandbox of the guest's own (refactor/31-cli.md, section 5.3): name the host and ask, on a
// terminal; without one, refuse unless --yes.
static bool restore_trusted(const char *snapshot, bool yes) {
    char host[256];
    if (yes || !vmia_restore_remote_host(snapshot, host, sizeof(host))) return true;
    fprintf(stderr,
            "vmia: the snapshot comes from %s\n"
            "vmia: this runs a program from a snapshot with your account's permissions; only restore snapshots you made or trust\n",
            host);
    if (!instance_input_terminal()) {
        fputs("vmia: no terminal to ask on; restore with --yes to restore it\n", stderr);
        return false;
    }
    fputs("Restore it? [y/N] ", stderr);
    fflush(stderr);
    char answer[16];
    if (!fgets(answer, sizeof(answer), stdin) || (strcmp(answer, "y\n") && strcmp(answer, "yes\n") &&
                                                  strcmp(answer, "Y\n") && strcmp(answer, "y\r\n") &&
                                                  strcmp(answer, "yes\r\n"))) {
        fputs("vmia: not restored\n", stderr);
        return false;
    }
    return true;
}

// One more process in the running instance `name` (vmia exec), if this host can.
static int exec_in(const RunSpec *spec, const char *name, const char *state_dir) {
    if (!instance_host.exec) {
        fputs("vmia: exec is not available on this host yet\n", stderr);
        return INSTANCE_FAILED;
    }
    return instance_exec(state_dir, name, spec);
}

// What the command line says, for as long as the instance it starts runs: static, because the
// instance's processes are host forks of this one that never return here, and what they still use
// of it (the RunSpec's arrays) must stay reachable to a leak check where this frame is gone.
static VmiaCommand command;
// Where the default environment is, which the RunSpec of `vmia shell` points into.
static DefaultEnvironment environment;

static int carry_out(int argc, char **argv);

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "trace")) return vmia_trace(argc, argv);
    int role = instance_role(argc, argv);
    if (role >= 0) return role;
    int status = carry_out(argc, argv);
    vmia_command_free(&command);
    return status;
}

static int carry_out(int argc, char **argv) {
    char error[256];
    if (vmia_command_parse(argc, argv, &command, error, sizeof(error))) {
        fprintf(stderr, "vmia: %s\n", error);
        fputs("Run vmia --help for the commands and their options.\n", stderr);
        return EXIT_USAGE;
    }
    if (command.kind == VMIA_HELP) {
        fputs(vmia_usage, stdout);
        return 0;
    }
    if (command.kind == VMIA_VERSION) {
        puts("vmia " VMIA_BUILD_VERSION " (" VMIA_BUILD_COMMIT ")");
        return 0;
    }
    if (command.kind == VMIA_PREFLIGHT) return vmia_preflight(command.snapshot, &command.spec);
    if (command.debug_help) {
        puts("Debugging switches (--debug KEY or --debug KEY=VALUE):");
        debug_options_print(stdout, instance_debug_options);
        return 0;
    }
    char buffer[4096];
    const char *state_dir = state_directory(buffer, sizeof(buffer));
    if (!state_dir) return INSTANCE_FAILED;
    if ((command.kind == VMIA_IMPORT || command.kind == VMIA_PULL || command.shell) &&
        default_environment_paths(state_dir, &environment)) {
        fprintf(stderr, "vmia: the state directory's path is too long: %s\n", state_dir);
        return INSTANCE_FAILED;
    }
    switch (command.kind) {
    case VMIA_RUN:
        // `vmia shell` is the run of the default environment (refactor/31-cli.md, section 2.1).
        if (command.shell) {
            int status = environment_prepare(&environment, instance_host.platform);
            if (status) return status;
            if (default_environment_spec(&command.spec, &environment, &instance_host, instance_input_terminal())) {
                fputs("vmia: out of memory\n", stderr);
                return INSTANCE_FAILED;
            }
        } else if (command.spec.root_kind == RUN_ROOT_IMAGE && command.spec.image &&
                   !run_spec_empty_root(&command.spec)) {
            // An installed image is its directory; the empty root (`scratch`) is none, the worker's
            // own tmpfs (core/fs/root.h).
            if (environment_resolve_image(state_dir, command.spec.image, environment.root, sizeof(environment.root)))
                return INSTANCE_FAILED;
            command.spec.root_kind = RUN_ROOT_DIRECTORY;
            command.spec.root = (RunMount){.host = environment.root, .guest = "/"};
            command.spec.image = NULL;
            if (!command.spec.argv.count) {
                if (run_strings_add(&command.spec.argv, "/bin/sh") || run_strings_add(&command.spec.argv, "-l")) {
                    fputs("vmia: out of memory\n", stderr);
                    return INSTANCE_FAILED;
                }
            }
        }
        return start(&command.spec, state_dir);
    case VMIA_RESTORE:
        if (!restore_trusted(command.spec.restore, command.yes)) return INSTANCE_FAILED;
        // Without --root, the root the snapshot names, kept here or fetched once (restore_root.h).
        if (command.spec.root_kind == RUN_ROOT_UNNAMED && !command.spec.handoff && !command.spec.standby) {
            int status = restore_find_root(state_dir, &command.spec);
            if (status) return status;
        }
        return start(&command.spec, state_dir);
    case VMIA_IMPORT:
        return environment_import(state_dir, &command.rest);
    case VMIA_IMAGES:
        return environment_images(state_dir);
    case VMIA_PULL:
        return environment_pull(&environment, state_dir, instance_host.platform, &command.rest);
    case VMIA_OCI2HTML:
        return oci_cmd_oci2html(state_dir, &command.rest);
    case VMIA_RM:
        return environment_rm(state_dir, &command.names);
    case VMIA_SNAPSHOT: {
        char word[48];
        const char *action = command.defer_sync ? "-hold-deferred" : command.hold ? "-hold" :
                             command.exit_after ? "-exit" : "";
        snprintf(word, sizeof(word), "snapshot%s%s%s", action, command.mappable ? " mappable" : "",
                 command.same_cpu ? " same-cpu" : "");
        if (command.output && !strncmp(command.output, "tcp://", 6)) {
            char tmp_snap[4096];
            if (snprintf(tmp_snap, sizeof(tmp_snap), "%s/postcopy-%s.snap", state_dir,
                         command.names.count ? command.names.items[0] : "app") >= (int)sizeof(tmp_snap)) {
                fputs("vmia: postcopy staging path is too long\n", stderr);
                return INSTANCE_FAILED;
            }
            int rc = request_each(state_dir, &command.names, word, tmp_snap);
            if (rc) return rc;
            char msg[256] = {0};
            int serr = instance_postcopy_serve(command.output, tmp_snap, msg, sizeof(msg));
            (void)remove(tmp_snap);
            if (serr) {
                fprintf(stderr, "vmia: %s\n", msg[0] ? msg : "postcopy serve failed");
                return INSTANCE_FAILED;
            }
            return 0;
        }
        return request_each(state_dir, &command.names, word, command.output);
    }
    case VMIA_PS: {
        // Every instance that has a name is a running one here: nothing of an instance is kept
        // once it ended, so -a adds none.
        int count = 0;
        if (instance_list(state_dir, print_listed, &count)) {
            fprintf(stderr, "vmia: cannot read the instances of %s\n", state_dir);
            return INSTANCE_FAILED;
        }
        return 0;
    }
    case VMIA_VOLUME: {
        char line[CONTROL_LINE_BYTES] = "volumes";
        if (command.volume && snprintf(line, sizeof(line), "volume-limit %llu %s", (unsigned long long)command.limit,
                                       command.volume) >= (int)sizeof(line)) {
            fputs("vmia: the guest path is too long\n", stderr);
            return EXIT_USAGE;
        }
        return request_each(state_dir, &command.names, line, NULL);
    }
    case VMIA_STOP:
        return request_each(state_dir, &command.names, "stop", NULL);
    case VMIA_WAIT:
        return request_each(state_dir, &command.names, "wait", NULL);
    case VMIA_EXEC:
        return exec_in(&command.spec, command.names.items[0], state_dir);
    case VMIA_DEVICE: {
        // `list`: the host's devices. Otherwise an instance's name and the command, as the
        // instance takes it: its words with one space between them.
        if (command.rest.count == 1 && !strcmp(command.rest.items[0], "list")) return instance_list_devices();
        char line[CONTROL_LINE_BYTES] = "";
        size_t used = 0;
        for (size_t i = 1; i < command.rest.count && used < sizeof(line); ++i)
            used += (size_t)snprintf(line + used, sizeof(line) - used, "%s%s", i > 1 ? " " : "", command.rest.items[i]);
        if (command.rest.count < 2 || used >= sizeof(line)) {
            fputs("vmia: device needs `list`, or an instance's name and a command, such as camera-attach\n", stderr);
            return EXIT_USAGE;
        }
        RunStrings one = {command.rest.items, 1};
        return request_each(state_dir, &one, line, NULL);
    }
    case VMIA_INSPECT:
        return instance_inspect(&command.rest);
    case VMIA_TRACE_DARWIN:
        return instance_trace_darwin(&command.rest);
    default:
        // The command line is right; this host cannot carry it out.
        fprintf(stderr, "vmia: %s is not available on this host yet\n", argv[1]);
        return INSTANCE_FAILED;
    }
}
