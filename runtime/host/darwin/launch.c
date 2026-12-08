// What macOS does for the command line (core/instance/launch.h; refactor/31-cli.md, section 7,
// step 4): `vmia` is cli/main.c with this file. An instance is a supervisor (instance.h), which
// this process forks and talks to over a private socket, and the worker it spawns for the guest's
// first process. Which worker is this build's: the AArch64 one in its sandboxed app bundle, or,
// built with VMIA_DARWIN_X86_64_WORKER (build_rosetta_macos.sh), the x86-64 one Rosetta runs, beside
// this program. What the worker runs it is told by a WorkerSpec (core/instance/worker_spec.h),
// made here from the RunSpec; neither reads an environment variable for a setting.
//
// An instance with a name (--name) is reached by `vmia stop`, `vmia snapshot` and `vmia device` at
// the same socket as on Linux (host/posix/control.h), which its supervisor answers at.
//
// Not here yet: vmia exec, --upper, -w, a second -v but at /root, images by name, --gui.

#include "instance.h"
#include "serial.h"
#include "switches.h"
#include "core/instance/launch.h"
#include "core/instance/window_setting.h"
#include "core/instance/worker_spec.h"
#include "engine/shadow/switches.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern char **environ;

#ifdef VMIA_DARWIN_X86_64_WORKER
static const char *const sandboxes[] = {"none", NULL};
const RunHost instance_host = {.platform = "linux/amd64", .sandboxes = sandboxes, .serial = true, .names = true};
const DebugOptionInfo *const instance_debug_options[] = {x86_shadow_debug_options, gdb_rsp_debug_options,
                                                         darwin_x86_debug_options, NULL};
// Beside this program.
static const char worker_name[] = "vmia-worker";
#else
static const char *const sandboxes[] = {"app-sandbox", NULL};
const RunHost instance_host = {.platform = "linux/arm64", .sandboxes = sandboxes, .serial = true, .names = true};
const DebugOptionInfo *const instance_debug_options[] = {window_debug_options, gdb_rsp_debug_options,
                                                         fixed_native_debug_options, NULL};
// The sandboxed app bundle beside this program (build.sh).
static const char worker_name[] = "ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker";
#endif

static int refuse(const char *setting, const char *why) {
    fprintf(stderr, "vmia: %s: %s\n", setting, why);
    return INSTANCE_FAILED;
}

// The worker beside this program's executable.
static int worker_path(char worker[PATH_MAX]) {
    char executable[PATH_MAX], resolved[PATH_MAX];
    uint32_t capacity = sizeof(executable);
    if (_NSGetExecutablePath(executable, &capacity)) return ENAMETOOLONG;
    if (!realpath(executable, resolved)) return errno;
    *strrchr(resolved, '/') = '\0';
    int length = snprintf(worker, PATH_MAX, "%s/%s", resolved, worker_name);
    return length < 0 || length >= PATH_MAX ? ENAMETOOLONG : 0;
}

// The guest's host directories as the supervisor holds them (rootfs.h): the root, and one more
// directory, at /root or anywhere else. What does not fit is refused, by the setting's name.
static int choose_directories(const RunSpec *spec, RootfsConfig *rootfs) {
    *rootfs = (RootfsConfig){
        .root = spec->root.host,
        .writable_root = !spec->root.read_only && !spec->root.immutable,
        .immutable_root = spec->root.immutable,
    };
    for (size_t i = 0; i < spec->mount_count; ++i) {
        const RunMount *mount = &spec->mounts[i];
        if (mount->immutable) return refuse("-v", "immutable is not available on macOS yet");
        if (!strcmp(mount->guest, "/root") && !rootfs->home && !mount->read_only) {
            rootfs->home = mount->host;
        } else if (!rootfs->volume && strcmp(mount->guest, "/")) {
            rootfs->volume = mount->host;
            rootfs->volume_guest = mount->guest;
            rootfs->volume_writable = !mount->read_only;
        } else {
            return refuse("-v", "macOS takes one directory at a guest path of its choice, and a writable /root");
        }
    }
    return 0;
}

// What this host cannot start yet, which the command line's rules (run_spec_check) leave to it.
static int check(const RunSpec *spec) {
    if (spec->upper) return refuse("--upper", "is not available on macOS yet");
    if (spec->cwd) return refuse("-w", "is not available on macOS yet");
#ifndef VMIA_DARWIN_X86_64_WORKER
    if (spec->cpu) return refuse("--cpu", "the AArch64 guest sees the host's own CPU");
    if (spec->insn_policy) return refuse("--insn-policy", "is the x86-64 worker's");
#endif
    return 0;
}

int instance_run(const RunSpec *spec) {
    int status = check(spec);
    if (status) return status;
    InstanceConfig config = {.egress = spec->egress};
    if ((status = choose_directories(spec, &config.rootfs))) return status;
    for (size_t i = 0; i < spec->serial_count; ++i) {
        int error = darwin_serial_authorize(&config.serial, spec->serials[i].host, spec->serials[i].guest);
        if (error) {
            fprintf(stderr, "vmia: --serial %s: %s\n", spec->serials[i].host, strerror(error));
            return INSTANCE_FAILED;
        }
    }
    char worker[PATH_MAX];
    int error = worker_path(worker);
    if (error) {
        fprintf(stderr, "vmia: cannot find the worker: %s\n", strerror(error));
        return INSTANCE_FAILED;
    }
    // A restore goes on from the snapshot, which the supervisor reads its process's pid from.
    int image = -1;
    if (spec->restore && (image = open(spec->restore, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)) < 0) {
        fprintf(stderr, "vmia: %s: %s\n", spec->restore, strerror(errno));
        return INSTANCE_FAILED;
    }
    WorkerSpec worker_spec;
    char *bytes = NULL;
    size_t size = 0;
    if (worker_spec_from_run(spec, environ, &worker_spec)) {
        status = refuse("vmia", "out of memory");
    } else {
        if (worker_spec_encode(&worker_spec, &bytes, &size)) status = refuse("vmia", "out of memory");
        worker_spec_free(&worker_spec);
    }
    // The guest reads the caller's standard input only with -i, as on every host.
    int input = status ? -1 : spec->interactive ? STDIN_FILENO : open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (!status && input < 0) status = refuse("/dev/null", strerror(errno));
    // The name is taken before anything starts, as on every host: a second instance of the name is
    // refused, and what a dead one left is taken over.
    PosixControlName name = {.listener = -1, .directory = -1};
    if (!status && spec->name) {
        char message[CONTROL_MESSAGE_BYTES];
        if (posix_control_listen(spec->state_dir, spec->name, &name, message, sizeof(message)))
            status = refuse("--name", message);
        else
            config.name = &name;
    }
    PrivateInstance own;
    if (!status && (error = instance_private_start(&own, worker, &config))) {
        fprintf(stderr, "vmia: cannot start the instance: %s\n", strerror(error));
        status = INSTANCE_FAILED;
        posix_control_release(&name);
    }
    if (!status) {
        status = instance_member(own.control, bytes, size, input, image);
        instance_private_stop(&own);
    }
    if (input >= 0 && input != STDIN_FILENO) close(input);
    if (image >= 0) close(image);
    // The specification holds the egress setting, whose proxy's credentials it may carry.
    if (bytes) memset(bytes, 0, size);
    free(bytes);
    return status;
}

// instance_list and instance_request are host/posix/instance_control.c's.

int instance_exec(const char *state_dir, const char *name, const RunSpec *spec) {
    (void)state_dir, (void)name, (void)spec;
    fputs("vmia: exec is not available on this host yet\n", stderr);
    return INSTANCE_FAILED;
}

// The host's serial ports, which --serial names.
int instance_list_devices(void) {
    int error = darwin_serial_list();
    if (!error) return 0;
    fprintf(stderr, "vmia: cannot list the host's serial ports: %s\n", strerror(error));
    return INSTANCE_FAILED;
}

