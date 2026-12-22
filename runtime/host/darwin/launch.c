// What macOS does for the command line (core/instance/launch.h; refactor/31-cli.md, section 4).
//
// `vmia` is one executable that is also every worker of its instances (instance_role): run as the
// command, it maps the RunSpec onto an instance, a supervisor process over the guest's host
// directories (instance.h, instance_service.h), and asks it for the first member, giving it the
// start record (worker_start.h) that the worker runs from. The AArch64 worker is the copy of this
// executable in ELFRuntimeWorker.app beside it, signed into the App Sandbox; the x86-64 build, the
// x86_64 slice of the universal vmia, which Rosetta runs on Apple Silicon, is its own worker, and
// the AArch64 slice hands it an x86-64 guest (hand_over; refactor/06-hosts.md section 6.4.7).
//
// An instance with a name answers at STATE_DIR/run/NAME (host/posix/control.h) from a thread of
// this process: `stop`, `exec`, `snapshot` of its first process (the worker's checkpoint gate,
// process.h), and the simulated camera.

#include "boot_ios.h"
#include "checkpoint_channel.h"
#include "darwin_display.h"
#include "darwin_guest.h"
#include "display/display_cocoa.h"
#include "darwin_trace.h"
#include "instance.h"
#include "vp_store.h"
#include <mbedtls/platform_util.h>
#include "instance_control.h"
#include "process.h"
#include "rootfs.h"
#include "serial.h"
#include "slice.h"
#include "worker_start.h"
#include "host/posix/cache_directory.h"
#include "host/posix/control.h"
#include "host/posix/preflight.h"
#include "host/posix/detach.h"
#include "host/posix/postcopy_tcp.h"
#include "host/posix/program_machine.h"
#include "host/posix/snapshot_lazy.h"
#include "core/snapshot/http_source.h"
#include "core/snapshot/snapshot.h"

#include "host/posix/errno_map.h"
#include "core/instance/control.h"
#include "core/host_sandbox.h"
#include "core/instance/launch.h"
#include "core/util/debug_options.h"

#include <copyfile.h>
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <pthread.h>
#include <removefile.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>

extern char **environ;

static int fail(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    fputs("vmia: ", stderr);
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
    va_end(arguments);
    return INSTANCE_FAILED;
}

// ---- The executable's roles -----------------------------------------------------------------------

// Forward declaration for worker_path (used by boot-darwin and instance_run).
static int worker_path(char worker[PATH_MAX], int unsandboxed);

static int copy_file_mode(const char *src, const char *dst, mode_t mode) {
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (out < 0) { close(in); return -1; }
    unsigned char buf[16384];
    ssize_t n;
    int err = 0;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) { err = -1; break; }
            off += w;
        }
        if (err) break;
    }
    if (n < 0) err = -1;
    close(out);
    close(in);
    return err;
}

// Metal discovers the driver through /System/Library/Extensions. Publish the entire
// signed bundle together, without hiding lower extensions or replacing a guest copy.
static int install_guest_metal_plugin(const char *dir, const char *upper) {
    char src[PATH_MAX], path[PATH_MAX], dst[PATH_MAX], staging[PATH_MAX];
    if (snprintf(src, sizeof(src), "%s/VMIAMetal.bundle", dir) >= (int)sizeof(src))
        return ENAMETOOLONG;
    struct stat st;
    if (lstat(src, &st)) return errno == ENOENT ? 0 : errno;
    if (!S_ISDIR(st.st_mode)) return ENOTDIR;

    const char *parents[] = {"System", "System/Library", "System/Library/Extensions"};
    for (size_t i = 0; i < sizeof(parents) / sizeof(parents[0]); ++i) {
        if (snprintf(path, sizeof(path), "%s/%s", upper, parents[i]) >= (int)sizeof(path))
            return ENAMETOOLONG;
        if (mkdir(path, 0755) && errno != EEXIST) return errno;
        if (lstat(path, &st)) return errno;
        if (!S_ISDIR(st.st_mode)) return ENOTDIR;
    }
    if (snprintf(dst, sizeof(dst), "%s/VMIAMetal.bundle", path) >= (int)sizeof(dst) ||
        snprintf(staging, sizeof(staging), "%s/.vmia-metal.XXXXXX", path) >= (int)sizeof(staging))
        return ENAMETOOLONG;
    if (!lstat(dst, &st)) return 0;
    if (errno != ENOENT) return errno;
    if (!mkdtemp(staging)) return errno;
    int error = 0;
    if (snprintf(path, sizeof(path), "%s/VMIAMetal.bundle", staging) >= (int)sizeof(path))
        error = ENAMETOOLONG;
    else if (copyfile(src, path, NULL, COPYFILE_RECURSIVE | COPYFILE_DATA | COPYFILE_STAT | COPYFILE_NOFOLLOW))
        error = errno;
    else if (renamex_np(path, dst, RENAME_EXCL) && errno != EEXIST)
        error = errno;
    removefile(staging, NULL, REMOVEFILE_RECURSIVE);
    return error;
}

static void install_guest_plugins(const char *worker, const char *upper) {
    char dir[PATH_MAX];
    const char *marker = strstr(worker, "/ELFRuntimeWorker.app/");
    size_t dlen = marker ? (size_t)(marker - worker) : 0;
    if (!dlen) {
        const char *slash = strrchr(worker, '/');
        if (!slash || slash == worker) return;
        dlen = (size_t)(slash - worker);
    }
    if (dlen >= sizeof(dir)) return;
    memcpy(dir, worker, dlen);
    dir[dlen] = '\0';

    int error = install_guest_metal_plugin(dir, upper);
    if (error) fprintf(stderr, "vmia: cannot install guest VMIAMetal.bundle (%s)\n", strerror(error));

    char src_plist[PATH_MAX], src_bin[PATH_MAX];
    if (snprintf(src_plist, sizeof(src_plist), "%s/VMIACamera.plugin/Contents/Info.plist", dir) >= (int)sizeof(src_plist) ||
        snprintf(src_bin, sizeof(src_bin), "%s/VMIACamera.plugin/Contents/MacOS/VMIACamera", dir) >= (int)sizeof(src_bin))
        return;
    if (access(src_plist, R_OK) != 0 || access(src_bin, R_OK) != 0) return;

    const char *dirs[] = {
        "Library", "Library/CoreMediaIO", "Library/CoreMediaIO/Plug-Ins", "Library/CoreMediaIO/Plug-Ins/DAL",
        "Library/CoreMediaIO/Plug-Ins/DAL/VMIACamera.plugin",
        "Library/CoreMediaIO/Plug-Ins/DAL/VMIACamera.plugin/Contents",
        "Library/CoreMediaIO/Plug-Ins/DAL/VMIACamera.plugin/Contents/MacOS",
    };
    char path[PATH_MAX];
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
        if (snprintf(path, sizeof(path), "%s/%s", upper, dirs[i]) < (int)sizeof(path))
            (void)mkdir(path, 0755);
    }
    if (snprintf(path, sizeof(path), "%s/Library/CoreMediaIO/Plug-Ins/DAL/.wh..wh..opq", upper) < (int)sizeof(path)) {
        int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0) close(fd);
    }
    if (snprintf(path, sizeof(path), "%s/Library/CoreMediaIO/Plug-Ins/DAL/VMIACamera.plugin/Contents/Info.plist", upper) < (int)sizeof(path))
        (void)copy_file_mode(src_plist, path, 0644);
    if (snprintf(path, sizeof(path), "%s/Library/CoreMediaIO/Plug-Ins/DAL/VMIACamera.plugin/Contents/MacOS/VMIACamera", upper) < (int)sizeof(path))
        (void)copy_file_mode(src_bin, path, 0755);
}

static int role_boot_darwin(int argc, char **argv) {
    const char *rootfs = NULL;
    const char *control = NULL;
    const char *upper = NULL;
    InstanceSettings settings = {0};
    const char *restore_path = NULL;
    int restore_lazy = 0;
    int unsandboxed = 0;
    int vp_fd = -1;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--control") && i + 1 < argc) {
            control = argv[++i];
        } else if (!strcmp(argv[i], "--vp-key-fd") && i + 1 < argc) {
            char *end;
            long fd = strtol(argv[++i], &end, 10);
            if (vp_fd >= 0 || *end || fd < 3 || fd > INT_MAX || fcntl((int)fd, F_SETFD, FD_CLOEXEC) < 0)
                return 2;
            vp_fd = (int)fd;
        } else if (!strcmp(argv[i], "--record") && i + 1 < argc) {
            settings.record = argv[++i];
            if (settings.record[0] != '/') return 2;
        } else if (!strcmp(argv[i], "--record-full")) {
            settings.record_full = 1;
        } else if (!strcmp(argv[i], "--upper") && i + 1 < argc) {
            upper = argv[++i];
        } else if (!strcmp(argv[i], "--restore") && i + 1 < argc) {
            restore_path = argv[++i];
        } else if (!strcmp(argv[i], "--lazy")) {
            restore_lazy = 1;
        } else if (!strcmp(argv[i], "--unsandboxed")) {
            unsandboxed = 1;
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            fputs("usage: vmia boot-darwin ROOTFS [--vp-key-fd FD] [--record /PATH] [--record-full] [--upper DIR] [--control SOCKET] [--unsandboxed] [--restore SNAP.vmia [--lazy]]\n", stdout);
            return 0;
        } else if (!rootfs && argv[i][0] != '-') {
            rootfs = argv[i];
        } else {
            fprintf(stderr, "vmia: boot-darwin: unexpected argument '%s'\n", argv[i]);
            return 2;
        }
    }
    if (!rootfs) {
        fputs("usage: vmia boot-darwin ROOTFS [--vp-key-fd FD] [--record /PATH] [--record-full] [--upper DIR] [--control SOCKET] [--unsandboxed] [--restore SNAP.vmia [--lazy]]\n", stderr);
        return 2;
    }
    if (upper) {
        if (!strcmp(rootfs, "/")) {
            char path[PATH_MAX];
            // Isolate host-installed third-party LaunchDaemons/LaunchAgents/helpers, host /Users,
            // and host /Volumes when reusing host / as read-only lower (keeps /System/* intact).
            const char *opaque_dirs[] = {
                "Library/LaunchDaemons",
                "Library/LaunchAgents",
                "Library/PrivilegedHelperTools",
                "Library/StartupItems",
                "Users",
                "Volumes",
            };
            if (snprintf(path, sizeof(path), "%s/Library", upper) < (int)sizeof(path)) (void)mkdir(path, 0755);
            for (size_t d = 0; d < sizeof(opaque_dirs) / sizeof(opaque_dirs[0]); ++d) {
                if (snprintf(path, sizeof(path), "%s/%s", upper, opaque_dirs[d]) < (int)sizeof(path))
                    (void)mkdir(path, 0755);
                if (snprintf(path, sizeof(path), "%s/%s/.wh..wh..opq", upper, opaque_dirs[d]) < (int)sizeof(path)) {
                    int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
                    if (fd >= 0) close(fd);
                }
            }
            if (snprintf(path, sizeof(path), "%s/Users/Shared", upper) < (int)sizeof(path))
                (void)mkdir(path, 01777);
            // Also whiteout the current host user's dslocal record so guest opendirectoryd/loginwindow
            // only sees guest users (e.g. vmia) and system accounts, never the host user.
            const char *host_user = getenv("USER");
            if (host_user && host_user[0] && strcmp(host_user, "root") != 0 && strcmp(host_user, "vmia") != 0) {
                const char *ds_parts[] = {"private/var/db", "private/var/db/dslocal",
                                          "private/var/db/dslocal/nodes", "private/var/db/dslocal/nodes/Default",
                                          "private/var/db/dslocal/nodes/Default/users"};
                for (size_t p = 0; p < sizeof(ds_parts) / sizeof(ds_parts[0]); ++p) {
                    if (snprintf(path, sizeof(path), "%s/%s", upper, ds_parts[p]) < (int)sizeof(path))
                        (void)mkdir(path, 0755);
                }
                if (snprintf(path, sizeof(path), "%s/private/var/db/dslocal/nodes/Default/users/.wh.%s.plist",
                             upper, host_user) < (int)sizeof(path)) {
                    int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
                    if (fd >= 0) close(fd);
                }
            }
        }
    }
    if (!getenv("ELFRUN_GRAPHICS")) setenv("ELFRUN_GRAPHICS", "1", 0);
    if (!getenv("ELFRUN_CACHE_DIR")) {
        char cache_dir[PATH_MAX];
        const char *vmia_home = getenv("VMIA_HOME");
        const char *home = getenv("HOME");
        int ok = 0;
        if (vmia_home && *vmia_home) {
            (void)mkdir(vmia_home, 0700);
            ok = snprintf(cache_dir, sizeof(cache_dir), "%s/cache", vmia_home) < (int)sizeof(cache_dir);
        } else if (home && *home) {
            char base[PATH_MAX];
            if (snprintf(base, sizeof(base), "%s/.vmia", home) < (int)sizeof(base)) {
                (void)mkdir(base, 0700);
                ok = snprintf(cache_dir, sizeof(cache_dir), "%s/cache", base) < (int)sizeof(cache_dir);
            }
        }
        if (ok) setenv("ELFRUN_CACHE_DIR", cache_dir, 0);
    }
    if (unsandboxed) setenv("ELFRUN_UNSANDBOXED", "1", 1);
    char worker[PATH_MAX];
    int error = worker_path(worker, unsandboxed);
    if (error) return fail("worker binary unavailable (%s)", strerror(error));
    if (upper && (!strcmp(rootfs, "/") || !strncmp(rootfs, "/:", 2))) {
        // Audio uses Apple's built-in /System/Library/Audio/Plug-Ins/HAL/AppleVirtIOSound.driver
        // matched natively via in-kernel IOKit (zero rootfs modification).
        install_guest_plugins(worker, upper);
    }
    if (settings.record_full && !settings.record) return 2;
    if (vp_fd >= 0) {
        // Consume and close before instance startup. Read one extra byte to
        // reject accidental concatenation, without putting key material in argv.
        unsigned char key[DARWIN_VP_KEY_SIZE + 1];
        size_t used = 0;
        while (used < sizeof(key)) {
            ssize_t n = read(vp_fd, key + used, sizeof(key) - used);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) { used = 0; break; }
            if (!n) break;
            used += (size_t)n;
        }
        close(vp_fd);
        int status;
        if (used != DARWIN_VP_KEY_SIZE) status = fail("read VP key: expected 32 bytes");
        else {
            settings.vp_key = key;
            status = instance_boot_darwin_restore(worker, rootfs, upper, control, restore_path, restore_lazy, &settings);
        }
        mbedtls_platform_zeroize(key, sizeof(key));
        return status;
    }
    if (restore_path || settings.record)
        return instance_boot_darwin_restore(worker, rootfs, upper, control, restore_path, restore_lazy, &settings);
    return instance_boot_darwin(worker, rootfs, upper, control);
}

static int role_snapshot_darwin(int argc, char **argv) {
    const char *control = NULL;
    const char *output = NULL;
    uint32_t options = 0;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            fputs("usage: vmia snapshot-darwin CONTROL_SOCKET OUTPUT.vmia [--stop]\n", stdout);
            return 0;
        } else if (!strcmp(argv[i], "--stop")) {
            options |= DARWIN_SNAPSHOT_STOP;
        } else if (!control && argv[i][0] != '-') {
            control = argv[i];
        } else if (!output && argv[i][0] != '-') {
            output = argv[i];
        } else {
            fprintf(stderr, "vmia: snapshot-darwin: unexpected argument '%s'\n", argv[i]);
            return 2;
        }
    }
    if (!control || !output) {
        fputs("usage: vmia snapshot-darwin CONTROL_SOCKET OUTPUT.vmia [--stop]\n", stderr);
        return 2;
    }
    int fd = open(output, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return fail("cannot create %s: %s", output, strerror(errno));
    DarwinInstanceSnapshotReply reply = {0};
    int err = darwin_instance_snapshot(control, fd, options, &reply);
    close(fd);
    if (err) {
        unlink(output);
        if (reply.message[0]) return fail("snapshot-darwin failed: %s (%s)", reply.message, strerror(err));
        return fail("snapshot-darwin failed: %s", strerror(err));
    }
    fprintf(stderr, "vmia: snapshot saved to %s (%llu bytes)\n", output, (unsigned long long)reply.bytes);
    return 0;
}

static int role_exec_darwin(int argc, char **argv) {
    if (argc < 4 || !strcmp(argv[2], "-h") || !strcmp(argv[2], "--help")) {
        fputs("usage: vmia exec-darwin CONTROL_SOCKET [--user UID:GID] COMMAND [ARGS...]\n", stderr);
        return (argc >= 3 && (!strcmp(argv[2], "-h") || !strcmp(argv[2], "--help"))) ? 0 : 2;
    }
    const char *control = argv[2];
    const char *user = "0:0";
    int cmd_idx = 3;
    if (cmd_idx + 1 < argc && !strcmp(argv[cmd_idx], "--user")) {
        user = argv[cmd_idx + 1];
        cmd_idx += 2;
    }
    if (cmd_idx >= argc) {
        fputs("usage: vmia exec-darwin CONTROL_SOCKET [--user UID:GID] COMMAND [ARGS...]\n", stderr);
        return 2;
    }
    static const char *const exec_debug[] = {"window=chunked:8", "window-fork=host"};
    WorkerStart start = {
        .argv = {.items = (const char **)&argv[cmd_idx], .count = (size_t)(argc - cmd_idx)},
        .debug = {.items = (const char **)exec_debug, .count = 2},
        .user = user,
        .allow_setuid = true,
        .gpu = RUN_GPU_OFF,
        .audio = true,
    };
    char *record = NULL;
    size_t size = 0;
    if (worker_start_encode(&start, &record, &size)) return fail("cannot encode exec-darwin start record");
    int streams[3] = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO};
    int32_t status = 0;
    int rc = instance_member(control, record, size, streams, NULL, -1, &status);
    free(record);
    if (rc) return rc;
    return (status & 0x7f) ? 128 + (status & 0x7f) : ((status >> 8) & 0xff);
}

static int role_inspect_darwin(int argc, char **argv) {
    int crashes_only = 0;
    const char *filter = NULL;
    // Where the workers write their reports: --debug darwin-diag-dir=DIR of the instance.
    const char *dir = "/tmp/vmia-diag";
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            fputs("usage: vmia inspect-darwin [--crashes] [--dir DIR] [COMM_OR_PID]\n"
                  "  Triggers live SIGINFO flight-recorder snapshots for all Darwin workers\n"
                  "  (or lists recorded crash reports with --crashes) from DIR (/tmp/vmia-diag), the\n"
                  "  instance's --debug darwin-diag-dir.\n",
                  stdout);
            return 0;
        }
        if (!strcmp(argv[i], "--crashes")) crashes_only = 1;
        else if (!strcmp(argv[i], "--dir") && i + 1 < argc && *argv[i + 1]) dir = argv[++i];
        else if (!filter) filter = argv[i];
        else {
            fprintf(stderr, "vmia: inspect-darwin: unexpected argument '%s'\n", argv[i]);
            return 2;
        }
    }
    if (!crashes_only) {
        // Remove stale inspect files and signal all live vmia workers.
        DIR *d = opendir(dir);
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d))) {
                if (!strncmp(ent->d_name, "inspect-", 8)) {
                    char path[PATH_MAX];
                    snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
                    unlink(path);
                }
            }
            closedir(d);
        }
        int n = proc_listallpids(NULL, 0);
        if (n > 0) {
            pid_t *pids = calloc((size_t)n, sizeof(*pids));
            if (pids) {
                int count = proc_listallpids(pids, n * (int)sizeof(*pids));
                char self_path[PATH_MAX] = "";
                uint32_t self_len = sizeof(self_path);
                (void)_NSGetExecutablePath(self_path, &self_len);
                const char *self_base = strrchr(self_path, '/');
                self_base = self_base ? self_base + 1 : self_path;
                for (int i = 0; i < count; ++i) {
                    if (pids[i] <= 1 || pids[i] == getpid()) continue;
                    char ppath[PROC_PIDPATHINFO_MAXSIZE] = "";
                    if (proc_pidpath(pids[i], ppath, sizeof(ppath)) <= 0) continue;
                    const char *base = strrchr(ppath, '/');
                    base = base ? base + 1 : ppath;
                    if (!strcmp(base, self_base) || !strcmp(base, "vmia") || !strcmp(base, "ELFRuntimeWorker"))
                        (void)kill(pids[i], SIGINFO);
                }
                free(pids);
            }
        }
        usleep(300000);
    }
    const char *prefix = crashes_only ? "crash-" : "inspect-";
    size_t plen = strlen(prefix);
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "vmia: inspect-darwin: cannot open %s: %s\n", dir, strerror(errno));
        return 1;
    }
    int shown = 0;
    struct dirent *ent;
    while ((ent = readdir(d))) {
        if (strncmp(ent->d_name, prefix, plen)) continue;
        char path[PATH_MAX];
        snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        char header[512] = "";
        if (!fgets(header, sizeof(header), f)) {
            fclose(f);
            continue;
        }
        if (filter && !strstr(ent->d_name, filter) && !strstr(header, filter)) {
            fclose(f);
            continue;
        }
        ++shown;
        if (!filter && !crashes_only) {
            // Compact one-line summary per process when no filter is given.
            fputs(header, stdout);
        } else {
            fputs(header, stdout);
            char line[1024];
            while (fgets(line, sizeof(line), f)) fputs(line, stdout);
            fputc('\n', stdout);
        }
        fclose(f);
    }
    closedir(d);
    if (!shown) printf("(no %s reports matching %s in %s)\n", crashes_only ? "crash" : "inspect", filter ? filter : "*", dir);
    return 0;
}

// This command line's words as they were given, which hand_over gives the x86-64 vmia. A copy:
// the parser cuts some words in place (cli/command.c, take_mount: "-v HOST:GUEST" becomes "HOST"),
// so argv after parsing is no longer the command line.
static char **command_words;

static void keep_command_words(int argc, char **argv) {
    char **words = calloc((size_t)argc + 1, sizeof(*words));
    if (!words) return;
    for (int i = 0; i < argc; ++i)
        if (!(words[i] = strdup(argv[i]))) {
            while (i--) free(words[i]);
            free(words);
            return;
        }
    command_words = words;
}

int instance_role(int argc, char **argv) {
    keep_command_words(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "boot-darwin")) return role_boot_darwin(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "boot-ios")) return role_boot_ios(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "snapshot-darwin")) return role_snapshot_darwin(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "exec-darwin")) return role_exec_darwin(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "inspect-darwin")) return role_inspect_darwin(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "trace-darwin")) return role_trace_darwin(argc, argv);
    if (argc >= 2 && !strcmp(argv[1], "stop-darwin")) {
        if (argc != 3) {
            fputs("usage: vmia stop-darwin CONTROL_SOCKET\n", stderr);
            return 2;
        }
        return instance_stop(argv[2]);
    }
    if (argc >= 2 && !strcmp(argv[1], "display")) {
        // --dump-png FILE: what `vmia run --gui=framebuffer --debug gui-dump-png=FILE` gives its viewer.
        int dumps = argc == 5 && !strcmp(argv[3], "--dump-png");
        if ((argc != 3 && !dumps) || !strcmp(argv[2], "-h") || !strcmp(argv[2], "--help")) {
            fputs("usage: vmia display CONTROL_SOCKET [--dump-png FILE]\n", stderr);
            return argc == 3 ? 0 : 2;
        }
        return darwin_display_viewer(argv[2], dumps ? argv[4] : NULL);
    }
    if (argc != 2 || strcmp(argv[1], WORKER_ROLE)) return -1;
    // Only a supervisor starts a worker (process.c), with its start record.
    char *bytes = NULL;
    WorkerStart start;
    int error = fcntl(WORKER_START_FD, F_GETFD) < 0 ? EBADF : worker_start_read(WORKER_START_FD, &bytes, &start);
    if (error) {
        fprintf(stderr, "vmia: %s is for the workers an instance starts (%s)\n", WORKER_ROLE, strerror(error));
        return INSTANCE_FAILED;
    }
    close(WORKER_START_FD);
    if (!start.unsafe && !getenv("ELFRUN_UNSANDBOXED")) {
        int want_hv = 0;
#if defined(__aarch64__)
        want_hv = !start.engine || strcmp(start.engine, "shadow") != 0;
#endif
        const HostSandboxPolicy policy = {
            .read_paths = NULL,
            .read_count = 0,
            .write_paths = NULL,
            .write_count = 0,
            .allow_network = !start.egress || strcmp(start.egress, "deny") != 0,
            .allow_hypervisor = want_hv,
        };
        if (host_sandbox_enter(&policy)) {
            fprintf(stderr, "vmia: cannot enter macOS Seatbelt sandbox (%s)\n", strerror(errno));
            worker_start_free(&start);
            free(bytes);
            return INSTANCE_FAILED;
        }
    }
    error = darwin_guest_watch_supervisor(WORKER_LIFETIME_FD);
    int status = error ? fail("cannot watch worker lifetime: %s", strerror(error)) : darwin_worker_main(&start);
    worker_start_free(&start);
    free(bytes);
    return status;
}

// The worker of this executable's instances: the copy in its sandboxed bundle beside it, or, for the
// x86-64 build, this executable itself. 0, or a host errno.
static int worker_path(char worker[PATH_MAX], int unsandboxed) {
    char executable[PATH_MAX], resolved[PATH_MAX];
    uint32_t capacity = sizeof(executable);
    if (_NSGetExecutablePath(executable, &capacity)) return ENAMETOOLONG;
    if (!realpath(executable, resolved)) return errno;
#if defined(__x86_64__)
    (void)unsandboxed;
    memcpy(worker, resolved, strlen(resolved) + 1);
    return 0;
#else
    if (unsandboxed) {
        memcpy(worker, resolved, strlen(resolved) + 1);
        return 0;
    }
    *strrchr(resolved, '/') = '\0';
    int length = snprintf(worker, PATH_MAX, "%s/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker", resolved);
    if (length < 0 || length >= PATH_MAX) return ENAMETOOLONG;
    return access(worker, X_OK) ? errno : 0;
#endif
}

// ---- Snapshots of the first process -----------------------------------------------------------------
//
// The first process of an instance with a name has the gate and the stream (process.h), where the
// worker takes snapshots (instance_host.snapshot). The worker freezes the guest when it reads
// CHECKPOINT_SAVE (or CHECKPOINT_SAVE_SAME_CPU) on its gate, sends the image through the stream
// (checkpoint_channel.h), takes this side's status of it, and says CHECKPOINT_READY on the gate; then
// CHECKPOINT_COMMIT ends it, CHECKPOINT_ABORT lets it go on. A snapshot it cannot take ends the
// stream with CHECKPOINT_STREAM_CANCEL and why: the process is not one a snapshot holds (core says
// which: another process in the instance, a program at fixed addresses, ...), and goes on. The control thread asks and
// carries the image to the client (take); the thread that waits for the member answers READY
// (publish), once the client has said whether the instance ends (resume).

typedef struct {
    int gate;   // this side of the gate
    int stream; // this side of the image stream
    pthread_mutex_t lock;
    pthread_cond_t decided;
    int pending;  // an image went to the client, and the worker waits for the answer
    int decision; // 0 while pending; 1: end, 2: go on
} Checkpoint;

static int take_snapshot(void *host, int same_cpu,
                         int (*emit)(void *context, const void *data, size_t size), void *context, char *message,
                         size_t capacity) {
    Checkpoint *checkpoint = host;
    if (!checkpoint) {
        snprintf(message, capacity, "this vmia's worker takes no snapshots");
        return -LINUX_ENOTSUP;
    }
    const char save = same_cpu ? CHECKPOINT_SAVE_SAME_CPU : CHECKPOINT_SAVE;
    if (checkpoint_channel_send(checkpoint->gate, &save, 1)) {
        snprintf(message, capacity, "the instance's first process has ended");
        return -LINUX_ESRCH;
    }
    static unsigned char buffer[1 << 16];
    int error = 0, emitted = 0;
    uint32_t length;
    for (;;) {
        if (checkpoint_channel_read(checkpoint->stream, &length, sizeof(length))) return -LINUX_EPIPE;
        if (!length || length == CHECKPOINT_STREAM_CANCEL) break;
        while (length) {
            size_t count = length < sizeof(buffer) ? length : sizeof(buffer);
            if (checkpoint_channel_read(checkpoint->stream, buffer, count)) return -LINUX_EPIPE;
            // A client that went away gets no more; the image is still read to its end.
            if (!error) error = emit(context, buffer, count);
            emitted = 1;
            length -= (uint32_t)count;
        }
    }
    if (length == CHECKPOINT_STREAM_CANCEL) {
        char why[CHECKPOINT_REASON_MAX + 1] = "";
        uint32_t size;
        if (checkpoint_channel_read(checkpoint->stream, &size, sizeof(size)) || size > CHECKPOINT_REASON_MAX ||
            checkpoint_channel_read(checkpoint->stream, why, size))
            return -LINUX_EPIPE;
        why[size] = 0;
        snprintf(message, capacity, "%s", why);
        return -LINUX_EAGAIN;
    }
    const uint32_t status = error || !emitted ? EIO : 0;
    if (status) {
        checkpoint_channel_send(checkpoint->stream, &status, sizeof(status));
        snprintf(message, capacity, "the snapshot did not reach the client");
        return error ? error : -LINUX_EIO;
    }
    pthread_mutex_lock(&checkpoint->lock);
    checkpoint->pending = 1;
    checkpoint->decision = 0;
    pthread_mutex_unlock(&checkpoint->lock);
    if (checkpoint_channel_send(checkpoint->stream, &status, sizeof(status))) return -LINUX_EPIPE;
    return 0;
}

static void resume_snapshot(void *host, int end) {
    Checkpoint *checkpoint = host;
    if (!checkpoint) return;
    pthread_mutex_lock(&checkpoint->lock);
    if (checkpoint->pending) {
        checkpoint->decision = end ? 1 : 2;
        pthread_cond_broadcast(&checkpoint->decided);
    }
    pthread_mutex_unlock(&checkpoint->lock);
}

// The worker's READY: 0 to end it (the client has the snapshot whole), else it goes on.
static int publish_snapshot(void *context) {
    Checkpoint *checkpoint = context;
    pthread_mutex_lock(&checkpoint->lock);
    while (checkpoint->pending && !checkpoint->decision) pthread_cond_wait(&checkpoint->decided, &checkpoint->lock);
    int end = checkpoint->pending && checkpoint->decision == 1;
    checkpoint->pending = 0;
    pthread_mutex_unlock(&checkpoint->lock);
    return end ? 0 : 1;
}

// ---- A member's start record ------------------------------------------------------------------------

static int is_http_url(const char *s) {
    return s && (!strncmp(s, "http://", 7) || !strncmp(s, "https://", 8));
}

static int is_remote_restore_url(const char *s) {
    return is_http_url(s) || (s && !strncmp(s, "tcp://", 6));
}

// The start record (worker_start.h) of a member of the instance `spec` starts, into *record and
// *size: its program `argv`, environment `env` and identity `user`, or the snapshot's process
// (`restore`); the rest, the instance's. The `first` member publishes the instance's ports. 0, E2BIG
// or ENOMEM.
#if defined(__x86_64__)
// This slice runs programs of an ARM architecture too, in an engine its worker chooses as it starts
// (worker/darwin_cross_engine.h): the platform of the program, or NULL for the slice's own.
static const char *program_platform(const RunSpec *spec, RunStrings argv, RunStrings env, const char *cwd) {
    if (spec->platform) return spec->platform;
    RunSpec look = *spec;
    look.argv = argv;
    look.cwd = cwd;
    GuestMachine machine;
    if (posix_program_machine(&look, &env, &machine)) return NULL;
    return machine == GUEST_AARCH64 || machine == GUEST_ARM ? "linux/arm64" : NULL;
}
#endif

static int member_record_ex(const RunSpec *spec, RunStrings argv, RunStrings env, const char *cwd, const char *user,
                            bool first, bool restore, bool ready, bool tty, uint16_t tty_cols, uint16_t tty_rows,
                            uint32_t restore_member, uint32_t restore_member_count, uint32_t restore_member_pid,
                            char **record, size_t *size) {
    char *remap = NULL;
    if (restore && run_spec_remap(spec, &remap)) return ENOMEM;
    WorkerStart start = {.argv = argv, .env = env, .cwd = cwd, .user = user, .restore = restore,
                         .restore_lazy = restore && spec->restore_lazy,
                         .standby = restore && spec->standby,
                         .restore_url = (restore && is_remote_restore_url(spec->restore)) ? spec->restore : NULL,
                         .root_url = (spec->root_kind == RUN_ROOT_PACK && is_http_url(spec->root.host)) ? spec->root.host : NULL,
                         .restore_member = restore_member,
                         .restore_member_count = restore_member_count,
                         .restore_member_pid = restore_member_pid,
                         .remap = remap, .ready = ready};
    worker_start_of_instance(spec, &start);
#if defined(__x86_64__)
    if (!restore) start.platform = program_platform(spec, argv, env, cwd);
#endif
    start.tty = tty;
    start.tty_cols = tty_cols;
    start.tty_rows = tty_rows;
    if (first) start.publish = spec->publish;
    int error = worker_start_encode(&start, record, size);
    free(remap);
    return !error ? 0 : error == -LINUX_E2BIG ? E2BIG : ENOMEM;
}

static int member_record(const RunSpec *spec, RunStrings argv, RunStrings env, const char *cwd, const char *user,
                         bool first, bool restore, bool ready, bool tty, uint16_t tty_cols, uint16_t tty_rows,
                         char **record, size_t *size) {
    return member_record_ex(spec, argv, env, cwd, user, first, restore, ready, tty, tty_cols, tty_rows, 0, 0, 0, record,
                            size);
}

static unsigned probe_restore_members(const RunSpec *spec, int image_fd,
                                      uint32_t member_pids[SNAPSHOT_SESSION_LIMIT]) {
    if (!spec->restore) return 1;
    SnapshotSessionSource *sess = calloc(1, sizeof(*sess));
    if (!sess) return 1;
    unsigned members = 1;
    if (image_fd >= 0) {
        PosixSnapshotFileSource fsrc;
        SnapshotSource src;
        if (!posix_snapshot_source_file_init(&src, &fsrc, image_fd) &&
            snapshot_session_read_source(&src, sess) == 1 && sess->session.members > 1) {
            members = sess->session.members;
            for (unsigned i = 0; i < members && i < SNAPSHOT_SESSION_LIMIT; ++i)
                member_pids[i] = sess->member_span[i].pid;
        }
    } else if (spec->restore && !strncmp(spec->restore, "tcp://", 6)) {
        SnapshotPostCopySource *pc = calloc(1, sizeof(*pc));
        SnapshotSource src;
        if (pc && !posix_postcopy_connect_tcp(spec->restore, &src, pc, NULL, 0)) {
            if (snapshot_session_read_source(&src, sess) == 1 && sess->session.members > 1) {
                members = sess->session.members;
                for (unsigned i = 0; i < members && i < SNAPSHOT_SESSION_LIMIT; ++i)
                    member_pids[i] = sess->member_span[i].pid;
            }
            snapshot_postcopy_client_destroy(pc);
        }
        free(pc);
    } else if (is_http_url(spec->restore)) {
        SnapshotHttpSource *hsrc = calloc(1, sizeof(*hsrc));
        SnapshotSource src;
        int allow_http = strncmp(spec->restore, "http://", 7) == 0;
        if (hsrc && !snapshot_source_http_init(&src, hsrc, NULL, spec->restore, allow_http)) {
            if (snapshot_session_read_source(&src, sess) == 1 && sess->session.members > 1) {
                members = sess->session.members;
                for (unsigned i = 0; i < members && i < SNAPSHOT_SESSION_LIMIT; ++i)
                    member_pids[i] = sess->member_span[i].pid;
            }
            snapshot_source_http_destroy(hsrc);
        }
        free(hsrc);
    }
    snapshot_session_source_release(sess);
    free(sess);
    return members;
}

typedef struct {
    const char *control;
    char *record;
    size_t size;
    int streams[3];
    InstanceCheckpoint checkpoint;
} RestorePeerArg;

static void *run_restore_peer(void *opaque) {
    RestorePeerArg *arg = opaque;
    int32_t status = 0;
    (void)instance_member(arg->control, arg->record, arg->size, arg->streams, &arg->checkpoint, -1, &status);
    free(arg->record);
    free(arg);
    return NULL;
}

// ---- The control channel of an instance with a name -------------------------------------------------

typedef struct {
    PosixControlName name;
    int wake[2]; // written when the instance has ended: the thread returns
    const RunSpec *spec;    // the run's: what an exec'd process has of the instance's settings
    const char *supervisor; // the instance's control socket (instance.h)
    Checkpoint *checkpoint; // the first process's snapshots; NULL where the worker takes none
    pthread_t thread;
    // The exec'd processes still running, each waited for by a thread of its own (exec_command).
    pthread_mutex_t lock;
    pthread_cond_t idle;
    size_t execs;
} Channel;

static void stop_instance(void *host) {
    const Channel *channel = host;
    instance_stop(channel->supervisor);
}

static int other_command(void *host, const char *command, char *message, size_t capacity) {
    const Channel *channel = host;
    int attach = !strcmp(command, "camera-attach");
    if (!attach && strcmp(command, "camera-detach")) {
        snprintf(message, capacity, "unknown command %.200s: this instance takes camera-attach and camera-detach", command);
        return -LINUX_EINVAL;
    }
    if (instance_camera(channel->supervisor, attach)) {
        snprintf(message, capacity, "the instance's camera did not change");
        return -LINUX_EIO;
    }
    return 0;
}

static int take(void *host, int same_cpu, int (*emit)(void *, const void *, size_t), void *context, char *message,
                size_t capacity) {
    return take_snapshot(((const Channel *)host)->checkpoint, same_cpu, emit, context, message, capacity);
}

static void resume(void *host, int end) { resume_snapshot(((const Channel *)host)->checkpoint, end); }

// One exec'd process: its thread starts it as a member of the instance, waits for it to end, and
// answers the client.
typedef struct {
    Channel *channel;
    int client;
    int streams[3];
    char *record;
    size_t size;
} Exec;

static void *run_exec(void *opaque) {
    Exec *exec = opaque;
    Channel *channel = exec->channel;
    int32_t status = 0;
    // A process that cannot start its program says why on the client's standard error, as the
    // first one does; a worker that cannot start at all is said on the run's, and ends with 125.
    if (instance_member(channel->supervisor, exec->record, exec->size, exec->streams, NULL, -1, &status))
        status = INSTANCE_FAILED << 8;
    ControlStream stream = posix_control_stream(&exec->client);
    (void)kernel_control_exited(&stream, status); // a client that went away leaves the process be
    close(exec->client);
    for (int fd = 0; fd < 3; ++fd) close(exec->streams[fd]);
    free(exec->record);
    free(exec);
    pthread_mutex_lock(&channel->lock);
    if (!--channel->execs) pthread_cond_broadcast(&channel->idle);
    pthread_mutex_unlock(&channel->lock);
    return NULL;
}

// exec (ControlHost.exec): one more member of the instance, a guest process with no parent there
// and a session of its own, started from the request's program, environment and identity and the
// run's other settings (member_record).
static int exec_command(void *host, const ControlStream *stream, char *message, size_t capacity) {
    Channel *channel = host;
    Exec *exec = calloc(1, sizeof(*exec));
    if (!exec) return -LINUX_ENOMEM;
    *exec = (Exec){.channel = channel, .client = -1, .streams = {-1, -1, -1}};
    void *request = NULL;
    size_t size = 0;
    ControlExec asked = {0};
    int decoded = 0;
    int error = posix_control_take_request(*(const int *)stream->stream, &request, &size, exec->streams);
    if (error) {
        snprintf(message, capacity, "cannot read the request (%d)", error);
        goto fail;
    }
    if ((error = kernel_control_exec_decode(request, size, &asked))) {
        snprintf(message, capacity, "the request is not one");
        goto fail;
    }
    decoded = 1;
    const RunStrings argv = {(const char **)asked.argv, asked.argc}, env = {(const char **)asked.env, asked.envc};
    error = member_record(channel->spec, argv, env, asked.cwd, asked.user ? asked.user : channel->spec->user, false, false,
                          false, asked.tty != 0, asked.tty_cols, asked.tty_rows, &exec->record, &exec->size);
    if (error) {
        snprintf(message, capacity, "%s", error == E2BIG ? "the arguments and environment are too long" : "out of memory");
        error = error == E2BIG ? -LINUX_E2BIG : -LINUX_ENOMEM;
        goto fail;
    }
    if ((exec->client = fcntl(*(const int *)stream->stream, F_DUPFD_CLOEXEC, 0)) < 0) {
        snprintf(message, capacity, "cannot keep the client: %s", strerror(errno));
        error = -LINUX_EMFILE;
        goto fail;
    }
    pthread_mutex_lock(&channel->lock);
    ++channel->execs;
    pthread_mutex_unlock(&channel->lock);
    pthread_t thread;
    if ((error = pthread_create(&thread, NULL, run_exec, exec))) {
        pthread_mutex_lock(&channel->lock);
        --channel->execs;
        pthread_mutex_unlock(&channel->lock);
        snprintf(message, capacity, "cannot start the process: %s", strerror(error));
        error = -LINUX_EAGAIN;
        goto fail;
    }
    pthread_detach(thread);
    kernel_control_exec_free(&asked);
    free(request);
    return 0;

fail:
    if (decoded) kernel_control_exec_free(&asked);
    free(request);
    if (exec->client >= 0) close(exec->client);
    for (int fd = 0; fd < 3; ++fd)
        if (exec->streams[fd] >= 0) close(exec->streams[fd]);
    free(exec->record);
    free(exec);
    return error;
}

// Answers the clients one after the other, until the instance has ended.
static void *serve_channel(void *opaque) {
    Channel *channel = opaque;
    const ControlHost host = {.take = take, .resume = resume, .stop = stop_instance, .other = other_command,
                              .exec = exec_command, .host = channel};
    for (;;) {
        struct pollfd waits[] = {{channel->name.listener, POLLIN, 0}, {channel->wake[0], POLLIN, 0}};
        if (poll(waits, 2, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (waits[1].revents) break;
        int client = accept(channel->name.listener, NULL, NULL);
        if (client < 0) continue;
        fcntl(client, F_SETFD, FD_CLOEXEC);
        int enabled = 1;
        setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
        ControlStream stream = posix_control_stream(&client);
        kernel_control_serve(&stream, &host);
        close(client);
    }
    return NULL;
}

// ---- The caller's terminal input -------------------------------------------------------------------
//
// The supervisor starts each worker in a process group of its own (process.c), which the caller's
// terminal does not let read: a worker reading STDIN_FILENO directly would stop (SIGTTIN). When
// STDIN_FILENO is a terminal, this process switches it to raw mode and forwards its bytes over a
// plain pipe to the worker's core/tty pseudo-terminal (no host openpty()).

typedef struct {
    int pipe_read, pipe_write;
    int wake[2];
    struct termios saved;
    int raw;
    int started;
    pthread_t thread;
} ConsoleInput;

static void write_all(int fd, const unsigned char *bytes, size_t size) {
    while (size) {
        ssize_t count = write(fd, bytes, size);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return;
        bytes += count;
        size -= (size_t)count;
    }
}

static void *carry_stdin(void *opaque) {
    ConsoleInput *console = opaque;
    unsigned char buffer[4096];
    for (;;) {
        struct pollfd waits[] = {
            {STDIN_FILENO, POLLIN, 0},
            {console->wake[0], POLLIN, 0},
        };
        int ready = poll(waits, 2, -1);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0 || waits[1].revents) break;
        if (waits[0].revents) {
            ssize_t count = read(STDIN_FILENO, buffer, sizeof(buffer));
            if (count > 0) write_all(console->pipe_write, buffer, (size_t)count);
            else if (!(count < 0 && errno == EINTR)) break;
        }
    }
    return NULL;
}

static int console_input_start(ConsoleInput *console, bool detach, int streams[3]) {
    *console = (ConsoleInput){.pipe_read = -1, .pipe_write = -1, .wake = {-1, -1}};
    for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; ++fd) {
        streams[fd] = fd;
        if (fcntl(fd, F_GETFD) < 0) {
            int null = open("/dev/null", O_RDWR | O_CLOEXEC);
            if (null < 0) return errno;
            if (null != fd) streams[fd] = null;
        }
    }
    if (detach || !isatty(STDIN_FILENO)) return 0;
    int in_pipe[2] = {-1, -1};
    if (pipe(in_pipe)) return errno;
    fcntl(in_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(in_pipe[1], F_SETFD, FD_CLOEXEC);
    if (pipe(console->wake)) {
        int error = errno;
        close(in_pipe[0]);
        close(in_pipe[1]);
        return error;
    }
    fcntl(console->wake[0], F_SETFD, FD_CLOEXEC);
    fcntl(console->wake[1], F_SETFD, FD_CLOEXEC);
    if (!tcgetattr(STDIN_FILENO, &console->saved)) {
        struct termios raw = console->saved;
        cfmakeraw(&raw);
        console->raw = !tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
    console->pipe_read = in_pipe[0];
    console->pipe_write = in_pipe[1];
    int error = pthread_create(&console->thread, NULL, carry_stdin, console);
    if (error) {
        if (console->raw) tcsetattr(STDIN_FILENO, TCSANOW, &console->saved);
        close(console->pipe_read);
        close(console->pipe_write);
        close(console->wake[0]);
        close(console->wake[1]);
        console->pipe_read = console->pipe_write = console->wake[0] = console->wake[1] = -1;
        return error;
    }
    console->started = 1;
    streams[STDIN_FILENO] = console->pipe_read;
    return 0;
}

static void console_input_end(ConsoleInput *console) {
    if (!console->started) return;
    (void)!write(console->wake[1], "", 1);
    pthread_join(console->thread, NULL);
    if (console->raw) tcsetattr(STDIN_FILENO, TCSANOW, &console->saved);
    close(console->pipe_read);
    close(console->pipe_write);
    close(console->wake[0]);
    close(console->wake[1]);
    console->started = 0;
}

// ---- vmia run, vmia restore -------------------------------------------------------------------------

// ---- An x86-64 guest on Apple Silicon: the x86_64 slice, under Rosetta ------------------------------
//
// vmia is one universal executable (host/darwin/slice.h). Its arm64 slice's worker runs AArch64
// guests; its x86_64 slice runs x86-64 ones, as its own launcher, supervisor and worker: under
// Rosetta on Apple Silicon, natively on an Intel Mac. The guest's machine is what core reads: the
// ELF header of its first program, found as the guest would find it (host/posix/program_machine.h),
// or its snapshot's header (kernel_snapshot_source_machine), or --platform. For an x86-64 one the
// arm64 slice replaces this process with the x86_64 slice of the same executable, with this command
// line, before it starts anything: the instance, its name, -d and what `vmia exec` and
// `vmia snapshot` reach are the x86_64 slice's (refactor/06-hosts.md section 6.4.7). What cannot be
// told beforehand (a pack at a URL, a post-copy snapshot) stays here, and this worker says it cannot
// run it.

#if defined(__aarch64__)
// The machine of the guest `spec` starts: 0 with *machine, or a negative errno when it cannot be
// told before the instance starts.
static int guest_machine(const RunSpec *spec, GuestMachine *machine) {
    if (spec->platform) {
        *machine = strcmp(spec->platform, "linux/amd64") ? GUEST_AARCH64 : GUEST_X86_64;
        return 0;
    }
    if (spec->restore) {
        SnapshotSource source;
        int error;
        if (is_http_url(spec->restore)) {
            SnapshotHttpSource *http = calloc(1, sizeof(*http));
            error = http ? snapshot_source_http_init(&source, http, NULL, spec->restore,
                                                     !strncmp(spec->restore, "http://", 7))
                         : -LINUX_ENOMEM;
            if (!error) {
                error = kernel_snapshot_source_machine(&source, machine);
                snapshot_source_http_destroy(http);
            }
            free(http);
            return error;
        }
        // A post-copy server (tcp://) serves the one restore that connects.
        if (is_remote_restore_url(spec->restore)) return -LINUX_ENOTSUP;
        int fd = open(spec->restore, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return -LINUX_ENOENT;
        PosixSnapshotFileSource file;
        error = posix_snapshot_source_file_init(&source, &file, fd);
        if (!error) error = kernel_snapshot_source_machine(&source, machine);
        close(fd);
        return error;
    }
    RunStrings environment = {0};
    if (run_spec_environment(spec, environ, &environment)) return -LINUX_ENOMEM;
    int error = posix_program_machine(spec, &environment, machine);
    free(environment.items);
    return error;
}

// Becomes the x86_64 slice of this executable when `spec` starts an x86-64 guest: the same process,
// the same descriptors and environment (posix_spawn with POSIX_SPAWN_SETEXEC, as execv, but with the
// slice named). Returns -1 for any other guest, -2 when `--engine auto` (or unset) should fall back
// to native `ir-jit` in this arm64 slice because Rosetta is absent (EBADARCH) or this vmia has no
// x86_64 slice (EBADEXEC), and INSTANCE_FAILED, with why, when that slice cannot be started.
static int hand_over(const RunSpec *spec) {
    GuestMachine machine;
    if (guest_machine(spec, &machine) || machine != GUEST_X86_64) return -1;
    int can_auto_ir_jit = !spec->restore && (!spec->engine || strcmp(spec->engine, "auto") == 0);
    char executable[PATH_MAX], resolved[PATH_MAX];
    uint32_t capacity = sizeof(executable);
    if (!command_words || _NSGetExecutablePath(executable, &capacity) || !realpath(executable, resolved))
        return fail("an x86-64 guest: cannot find this executable, whose x86_64 part runs it");
    char *command = command_words[0];
    command_words[0] = resolved;
    posix_spawnattr_t attributes;
    int error = posix_spawnattr_init(&attributes);
    if (error) return fail("an x86-64 guest: %s", strerror(error));
    error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETEXEC);
    if (!error) error = darwin_spawn_slice(&attributes, CPU_TYPE_X86_64);
    if (!error) {
        fflush(NULL);
        error = posix_spawn(NULL, resolved, NULL, &attributes, command_words, environ);
    }
    posix_spawnattr_destroy(&attributes);
    command_words[0] = command;
    // Without Rosetta the kernel will not run an x86_64 slice (EBADARCH); without an x86_64 slice
    // (a thin arm64 vmia) it cannot honour the preference (EBADEXEC). When `--engine` is unset or
    // `auto` (and not restoring a shadow snapshot), run the x86-64 guest natively in this arm64
    // slice via `ir-jit`.
    if ((error == EBADARCH || error == EBADEXEC) && can_auto_ir_jit) return -2;
    if (error == EBADARCH)
        return fail("an x86-64 guest, which --engine shadow / restore runs under Rosetta, and Rosetta is not installed: "
                    "install it with `softwareupdate --install-rosetta --agree-to-license`, or use `--engine ir-jit`");
    if (error == EBADEXEC)
        return fail("an x86-64 guest, and this vmia (%s) has no x86_64 part: the release's vmia is universal "
                    "(lipo -archs %s says x86_64 arm64), or use `--engine ir-jit`", resolved, resolved);
    return fail("an x86-64 guest: cannot start the x86_64 part of %s: %s", resolved, strerror(error));
}
#endif

// Whether macOS can start `spec` beyond what instance_host says. NULL, or why not.
static const char *unsupported(const RunSpec *spec) {
    if (spec->restore && spec->argv.count) return "a restore takes no program";
#ifndef VMIA_HAS_COCOA
    // The release archive cross-built on Linux (tools/build_macos_cross.sh) links no Objective-C:
    // no window and no Metal device (host/darwin/objc_absent.c, refactor/51-release.md).
    if (spec->gui && strcmp(spec->gui, "headless") && strcmp(spec->gui, "headless-once") && strcmp(spec->gui, "host"))
        return "--gui with a window is not in this build (it has no Cocoa); --gui=headless is";
    if (spec->gpu == RUN_GPU_ON) return "--gpu is not in this build (it has no Metal)";
#endif
    return NULL;
}

// The start record of the first process.
static int start_record(const RunSpec *spec, char **record, size_t *size) {
    RunStrings environment = {0};
    if (!spec->restore && run_spec_environment(spec, environ, &environment)) return ENOMEM;
    bool use_tty = !spec->detach && !spec->restore &&
                   (spec->tty || (isatty(STDIN_FILENO) && isatty(STDOUT_FILENO)));
    uint16_t cols = 0, rows = 0;
    if (use_tty) {
        if (spec->tty_cols > 0) cols = (uint16_t)spec->tty_cols;
        if (spec->tty_rows > 0) rows = (uint16_t)spec->tty_rows;
        if (!cols || !rows) {
            struct winsize ws = {.ws_col = 80, .ws_row = 24};
            for (int fd = STDOUT_FILENO; fd >= STDIN_FILENO; --fd)
                if (isatty(fd) && !ioctl(fd, TIOCGWINSZ, &ws) && ws.ws_col && ws.ws_row) break;
            if (!cols) cols = ws.ws_col ? ws.ws_col : 80;
            if (!rows) rows = ws.ws_row ? ws.ws_row : 24;
        }
    }
    int error = member_record(spec, spec->argv, environment, spec->cwd, spec->user, true, spec->restore != NULL, spec->detach,
                              use_tty, cols, rows, record, size);
    free(environment.items);
    return error;
}

// Only the supervisor's private datagram socket speaks the framebuffer protocol.
// The public socket of a named run is a stream for ps, stop, exec and snapshot.
static int spawn_framebuffer_viewer(pid_t *viewer, char *control) {
    char executable[PATH_MAX];
    uint32_t size = sizeof(executable);
    if (_NSGetExecutablePath(executable, &size)) return ENAMETOOLONG;
    // The launcher's switches are set (cli/main.c): a frame file goes to the viewer that shows the frames.
    char *dump_png = (char *)debug_option("gui-dump-png");
    char *argv[] = {executable, "display", control, dump_png ? "--dump-png" : NULL, dump_png, NULL};
    posix_spawnattr_t attr;
    int error = posix_spawnattr_init(&attr);
    if (error) return error;
    posix_spawn_file_actions_t actions;
    error = posix_spawn_file_actions_init(&actions);
    if (!error) {
        error = posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
        if (!error) error = darwin_spawn_slice(&attr, DARWIN_SLICE_SELF);
        for (int fd = 0; !error && fd <= STDERR_FILENO; ++fd)
            if (fcntl(fd, F_GETFD) >= 0) error = posix_spawn_file_actions_addinherit_np(&actions, fd);
        if (!error) error = posix_spawn(viewer, executable, &actions, &attr, argv, environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    posix_spawnattr_destroy(&attr);
    return error;
}

typedef struct {
    int control;
    int wake[2];
    pthread_t thread;
    int active;
} HostClipboardBridge;

static void *host_clipboard_bridge_main(void *arg) {
    HostClipboardBridge *bridge = arg;
    char buf[DARWIN_INSTANCE_CLIPBOARD_MAX];
    char url_buf[DARWIN_INSTANCE_OPEN_URL_MAX + 1];
    int64_t host_cc = -1;
    uint64_t guest_serial = 0;
    uint64_t url_serial = 0;
    size_t len = 0;
    if (cocoa_clipboard_poll(&host_cc, buf, sizeof(buf), &len) && len > 0)
        darwin_instance_clipboard_set(bridge->control, buf, len);
    for (;;) {
        struct pollfd pfd = {.fd = bridge->wake[0], .events = POLLIN};
        int pr = poll(&pfd, 1, 150);
        uint64_t next_serial = 0;
        uint32_t origin = 0;
        len = 0;
        if (!darwin_instance_clipboard_get(bridge->control, guest_serial, &next_serial, &origin,
                                           buf, sizeof(buf), &len)) {
            guest_serial = next_serial;
            if (origin == 2 && len > 0)
                cocoa_clipboard_write(buf, len, &host_cc);
        }
        uint64_t next_url_serial = 0;
        size_t url_len = 0;
        if (!darwin_instance_open_url_get(bridge->control, url_serial, &next_url_serial,
                                          url_buf, DARWIN_INSTANCE_OPEN_URL_MAX, &url_len)) {
            url_serial = next_url_serial;
            if (url_len > 0) {
                url_buf[url_len] = '\0';
                cocoa_open_url(url_buf);
            }
        }
        if (pr > 0) break;
        len = 0;
        if (cocoa_clipboard_poll(&host_cc, buf, sizeof(buf), &len) && len > 0)
            darwin_instance_clipboard_set(bridge->control, buf, len);
    }
    return NULL;
}

static uint64_t ir_cache_fnv1a(uint64_t h, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

// The directory held to its budget before an instance takes from it (host/posix/cache_directory.h).
static void prune_ir_jit_cache_dir(const char *dir_path) {
    int directory = open(dir_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) return;
    const char *budget = debug_option("translation-cache-limit");
    (void)posix_cache_directory_trim(directory, NULL, budget ? strtoull(budget, NULL, 0) : 0);
    close(directory);
}

static const char *prepare_ir_jit_cache_path(const RunSpec *spec, char *out, size_t cap) {
    if (!spec || spec->restore || !spec->argv.count || !spec->argv.items[0]) return NULL;
    if (!spec->engine || strcmp(spec->engine, "ir-jit") != 0) return NULL;
    if (debug_option("no-translation-cache")) return NULL;
    const char *share_opt = debug_option("shadow-share");
    if (share_opt && strcmp(share_opt, "off") == 0) return NULL;

    if (!spec->state_dir || !*spec->state_dir) return NULL;
    char cdir[PATH_MAX], dir[PATH_MAX];
    if (snprintf(cdir, sizeof(cdir), "%s/cache", spec->state_dir) >= (int)sizeof(cdir) ||
        snprintf(dir, sizeof(dir), "%s/ir-jit", cdir) >= (int)sizeof(dir)) {
        return NULL;
    }
    (void)mkdir(spec->state_dir, 0700);
    (void)mkdir(cdir, 0700);
    (void)mkdir(dir, 0700);
    prune_ir_jit_cache_dir(dir);

    char resolved_root[PATH_MAX];
    const char *root_id = "";
    if (spec->root.host && *spec->root.host) {
        root_id = realpath(spec->root.host, resolved_root) ? resolved_root : spec->root.host;
    } else if (spec->root_source && *spec->root_source) {
        root_id = spec->root_source;
    }
    const char *cpu_id = (spec->cpu && *spec->cpu) ? spec->cpu : "default";
    const char *prog_id = spec->argv.items[0];
    static const char tag[] = "darwin-aarch64-ir-jit-x86_64-v1";
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    h = ir_cache_fnv1a(h, tag, sizeof(tag));
    h = ir_cache_fnv1a(h, root_id, strlen(root_id) + 1u);
    h = ir_cache_fnv1a(h, cpu_id, strlen(cpu_id) + 1u);
    h = ir_cache_fnv1a(h, prog_id, strlen(prog_id) + 1u);
    if (snprintf(out, cap, "%s/%016llx.ijc", dir, (unsigned long long)h) >= (int)cap) return NULL;
    return out;
}

int instance_run(const RunSpec *spec) {
    // The viewer consumes Darwin scanout directly. No Wayland server in the worker.
    const char *refused = unsupported(spec);
    if (refused) return fail("%s", refused);
    RunSpec local = *spec;
    int mutated = 0;
#if defined(__aarch64__)
    if (!spec->engine || strcmp(spec->engine, "ir-jit") != 0) {
        int handed = hand_over(spec);
        if (handed >= 0) return handed;
        if (handed == -2) {
            local.engine = "ir-jit";
            mutated = 1;
        }
    }
#endif
    int framebuffer = spec->gui && !strcmp(spec->gui, "framebuffer");
    if (framebuffer) {
        local.gui = NULL;
        mutated = 1;
    }
    if (mutated) spec = &local;
    pid_t viewer = -1;
    // -d: the instance is the child's; this process waits until its first worker says it runs
    // (host/posix/detach.h, WORKER_READY_FD).
    int detached;
    if (spec->detach) {
        int ran = posix_detach(spec, &detached);
        if (ran) return ran < 0 ? INSTANCE_FAILED : detached;
    }
    char message[256];
    RootfsConfig rootfs;
    if (rootfs_config_from_spec(spec, &rootfs, message, sizeof(message))) return fail("%s", message);
    static HostSerialConfig serial;
    for (size_t i = 0; i < spec->serial_count; ++i) {
        int error = darwin_serial_authorize(&serial, spec->serials[i].host, spec->serials[i].guest);
        if (error) return fail("--serial %s:%s: %s", spec->serials[i].host, spec->serials[i].guest, strerror(error));
    }
    char ir_cache_path[PATH_MAX];
    const char *ir_cache = prepare_ir_jit_cache_path(spec, ir_cache_path, sizeof(ir_cache_path));
    const InstanceSettings settings = {.gui_host = spec->gui && !strcmp(spec->gui, "host"),
                                       .egress = spec->egress, .serial = &serial, .record = spec->record,
                                       .record_full = spec->record_full, .record_tid = spec->record_tid,
                                       .ir_jit_cache_path = ir_cache};
#if !defined(__aarch64__)
    if (spec->engine && strcmp(spec->engine, "hv") == 0)
        return fail("--engine hv is only supported on macOS Apple Silicon");
#endif
    int unsandboxed = spec->unsafe || strcmp(run_spec_sandbox(spec, &instance_host), "none") == 0;
    if (spec->engine && strcmp(spec->engine, "hv") == 0) unsandboxed = 1;
    for (size_t di = 0; di < spec->debug.count && !unsandboxed; ++di)
        if (strcmp(spec->debug.items[di], "engine=hv") == 0) unsandboxed = 1;
    char worker[PATH_MAX];
    int error = worker_path(worker, unsandboxed);
    if (error) return fail("cannot find the worker beside vmia: %s", strerror(error));
    if (spec->upper && spec->root.host && !strcmp(spec->root.host, "/")) {
        install_guest_plugins(worker, spec->upper);
    }
    char *record;
    size_t size;
    if ((error = start_record(spec, &record, &size)))
        return fail("%s", error == E2BIG ? "the arguments and environment are too long" : "out of memory");

    int status = INSTANCE_FAILED;
    int image = -1, gate[2] = {-1, -1}, stream[2] = {-1, -1};
    Checkpoint checkpoint = {.gate = -1, .stream = -1, .lock = PTHREAD_MUTEX_INITIALIZER,
                             .decided = PTHREAD_COND_INITIALIZER};
    const WorkerCheckpointPublisher publisher = {.publish = publish_snapshot, .context = &checkpoint};
    InstanceCheckpoint member = {.restore = -1, .stream = -1, .worker_gate = -1, .launcher_gate = -1};
    Channel channel = {.name = {.listener = -1, .directory = -1}, .wake = {-1, -1}, .spec = spec,
                       .lock = PTHREAD_MUTEX_INITIALIZER, .idle = PTHREAD_COND_INITIALIZER};
    int serving = 0;
    PrivateInstance own = {.supervisor = -1};
    HostClipboardBridge clip_bridge = {.control = -1, .wake = {-1, -1}, .active = 0};

    unsigned restore_members = 1;
    uint32_t restore_member_pids[SNAPSHOT_SESSION_LIMIT] = {0};
    rootfs.pinned_pack = -1;
    if (spec->handoff) {
        char pack_hash[65];
        const char *why = posix_handoff_open(spec->root.host, spec->restore, spec->root.read_only, spec->standby,
                                             &rootfs.pinned_pack, &image, pack_hash);
        if (why) {
            fail("handoff: %s", why);
            goto done;
        }
        rootfs.mounts[0].flags |= ROOTFS_PINNED;
    }
    if (spec->restore && !is_remote_restore_url(spec->restore)) {
        if (!spec->handoff && (image = open(spec->restore, O_RDONLY | O_NOFOLLOW | O_CLOEXEC)) < 0) {
            fail("cannot open the snapshot %s: %s", spec->restore, strerror(errno));
            goto done;
        }
        member.restore = image;
        restore_members = probe_restore_members(spec, image, restore_member_pids);
    } else if (spec->restore && is_remote_restore_url(spec->restore)) {
        member.restore_remote = 1;
        restore_members = probe_restore_members(spec, -1, restore_member_pids);
    }
    if (restore_members > 1) {
        free(record);
        record = NULL;
        size = 0;
        RunStrings no_env = {0};
        if ((error = member_record_ex(spec, spec->argv, no_env, spec->cwd, spec->user, true, true, spec->detach,
                                      false, 0, 0, 0, restore_members, restore_member_pids[0], &record, &size))) {
            fail("cannot encode session restore record");
            goto done;
        }
    }
    // Shadow's checkpoint reservation cannot map dyld_sim's fixed shared cache.
    // Keep ps/exec/stop available without putting a framebuffer guest in that layout.
    int ir_jit = spec->engine && !strcmp(spec->engine, "ir-jit");
    if (spec->name && instance_host.snapshot && !framebuffer && !ir_jit) {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, gate) || socketpair(AF_UNIX, SOCK_STREAM, 0, stream)) {
            fail("cannot make the checkpoint channel: %s", strerror(errno));
            goto done;
        }
        for (int i = 0; i < 2; ++i) {
            fcntl(gate[i], F_SETFD, FD_CLOEXEC);
            fcntl(stream[i], F_SETFD, FD_CLOEXEC);
        }
        int enabled = 1;
        setsockopt(gate[0], SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
        setsockopt(stream[0], SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
        checkpoint.gate = gate[0];
        checkpoint.stream = stream[0];
        member.stream = stream[1];
        member.worker_gate = gate[1];
        member.launcher_gate = gate[0];
        member.publisher = &publisher;
        channel.checkpoint = &checkpoint;
    }
    if (spec->name && posix_control_listen(spec->state_dir, spec->name, &channel.name, message, sizeof(message))) {
        fail("%s", message);
        goto done;
    }
    if ((error = instance_private_start(&own, worker, &rootfs, &settings))) {
        fail("cannot start the instance: %s", strerror(error));
        goto done;
    }
    if (settings.gui_host && !pipe(clip_bridge.wake)) {
        clip_bridge.control = darwin_instance_control_socket(own.control, 0);
        if (clip_bridge.control >= 0 &&
            !pthread_create(&clip_bridge.thread, NULL, host_clipboard_bridge_main, &clip_bridge)) {
            clip_bridge.active = 1;
        } else {
            if (clip_bridge.control >= 0) close(clip_bridge.control);
            clip_bridge.control = -1;
            close(clip_bridge.wake[0]);
            close(clip_bridge.wake[1]);
            clip_bridge.wake[0] = clip_bridge.wake[1] = -1;
        }
    }
    if (framebuffer && (error = spawn_framebuffer_viewer(&viewer, own.control))) {
        fail("cannot start the framebuffer viewer: %s", strerror(error));
        goto done;
    }
    if (spec->name) {
        channel.supervisor = own.control;
        if (pipe(channel.wake) || (error = pthread_create(&channel.thread, NULL, serve_channel, &channel))) {
            fail("cannot answer as %s: %s", spec->name, strerror(errno));
            goto done;
        }
        serving = 1;
    }
    ConsoleInput console;
    int streams[3];
    if ((error = console_input_start(&console, spec->detach, streams))) {
        fail("cannot give the guest a terminal: %s", strerror(error));
        goto done;
    }
    pthread_t peer_threads[SNAPSHOT_SESSION_LIMIT];
    unsigned peer_thread_count = 0;
    if (restore_members > 1) {
        RunStrings no_env = {0};
        for (unsigned i = 1; i < restore_members; ++i) {
            RestorePeerArg *arg = calloc(1, sizeof(*arg));
            if (!arg) continue;
            if (member_record_ex(spec, spec->argv, no_env, spec->cwd, spec->user, false, true, false,
                                 false, 0, 0, i, restore_members, restore_member_pids[i], &arg->record, &arg->size)) {
                free(arg);
                continue;
            }
            arg->control = own.control;
            for (int s = 0; s < 3; ++s) arg->streams[s] = streams[s];
            arg->checkpoint = (InstanceCheckpoint){
                .restore = member.restore, .restore_remote = member.restore_remote,
                .stream = -1, .worker_gate = -1, .launcher_gate = -1,
            };
            if (!pthread_create(&peer_threads[peer_thread_count], NULL, run_restore_peer, arg)) {
                ++peer_thread_count;
            } else {
                free(arg->record);
                free(arg);
            }
        }
    }
    int32_t ended;
    status = instance_member(own.control, record, size, streams, spec->restore || channel.checkpoint ? &member : NULL,
                             posix_detach_end(), &ended);
    if (!status) status = kernel_control_shell_status(ended);
    for (unsigned i = 0; i < peer_thread_count; ++i) pthread_join(peer_threads[i], NULL);
    console_input_end(&console);

done:
    if (clip_bridge.active) {
        (void)!write(clip_bridge.wake[1], "", 1);
        pthread_join(clip_bridge.thread, NULL);
        close(clip_bridge.control);
        close(clip_bridge.wake[0]);
        close(clip_bridge.wake[1]);
    }
    if (serving) {
        (void)!write(channel.wake[1], "", 1);
        pthread_join(channel.thread, NULL);
    }
    instance_private_stop(&own);
    if (viewer > 0) {
        // A closed window may have already ended the viewer.
        kill(viewer, SIGTERM);
        while (waitpid(viewer, NULL, 0) < 0 && errno == EINTR) {}
    }
    // The instance has ended, and with it every exec'd process: their threads answer their clients.
    pthread_mutex_lock(&channel.lock);
    while (channel.execs) pthread_cond_wait(&channel.idle, &channel.lock);
    pthread_mutex_unlock(&channel.lock);
    posix_control_release(&channel.name);
    const int fds[] = {rootfs.pinned_pack, image, gate[0], gate[1], stream[0], stream[1], channel.wake[0], channel.wake[1]};
    for (size_t i = 0; i < sizeof(fds) / sizeof(fds[0]); ++i)
        if (fds[i] >= 0) close(fds[i]);
    free(record);
    return status;
}

// ---- The other commands -------------------------------------------------------------------------
//
// vmia exec, vmia ps, vmia stop and vmia snapshot are host/posix/launch_client.c's.

// The host's serial ports, which --serial gives an instance.
int instance_list_devices(void) {
    int error = darwin_serial_list();
    return error ? fail("cannot list the serial ports: %s", strerror(error)) : 0;
}
