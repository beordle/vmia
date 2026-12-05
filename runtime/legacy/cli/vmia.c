#define _DARWIN_C_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <pthread.h>
#include <removefile.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <util.h>

#include "../gui/wayland/wayland.h"
#include "../gui/gtk_checkpoint/control.h"
#include "../gui/cocoa/display_cocoa.h"
#include "../gui/cocoa/tray_cocoa.h"
#include "../macos/audio.h"
#include "../perf/darwin/perf.h"
#include "../perf/darwin/record.h"
#include "../bundle/payload.h"
#include "../bundle/windows_pack.h"
#include "../gui/macos_gpu/renderer.h"

#ifdef VMIA_EMBED_RUNTIME
#include "embedded_runtime.h"
#endif

enum { MAX_ARGS = 512, MAX_ENVS = 128 };

static char g_repo_root[PATH_MAX];
static char g_app_contents[PATH_MAX];
static char g_state_dir[PATH_MAX];
static char g_images_dir[PATH_MAX];
static char g_runtimes_dir[PATH_MAX];
static char g_containers_dir[PATH_MAX];
static int g_perf_channel = -1;
static PerfRecording *g_perf_recording;

static const char *ALPINE_ARM64_URL =
    "https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/aarch64/alpine-minirootfs-3.21.3-aarch64.tar.gz";
static const char *ALPINE_X64_URL =
    "https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz";

static void die(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
static void die(const char *fmt, ...) {
    va_list ap;
    fprintf(stderr, "vmia: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

static int path_is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static int path_is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static int path_exists_or_symlink(const char *p) {
    struct stat st;
    return lstat(p, &st) == 0;
}

static int mkdir_p(const char *dir) {
    char tmp[PATH_MAX];
    if (strlen(dir) >= sizeof(tmp)) return -1;
    strcpy(tmp, dir);
    for (char *p = tmp + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) && errno != EEXIST) return -1;
    return 0;
}

static void locate_app_contents(void) {
    char executable[PATH_MAX], resolved[PATH_MAX];
    uint32_t capacity = sizeof(executable);
    if (_NSGetExecutablePath(executable, &capacity) || !realpath(executable, resolved)) return;
    char *slash = strrchr(resolved, '/');
    if (!slash) return;
    *slash = '\0';
    static const char suffix[] = "/Contents/MacOS";
    size_t length = strlen(resolved);
    if (length < sizeof(suffix) - 1 || strcmp(resolved + length - (sizeof(suffix) - 1), suffix)) return;
    *strrchr(resolved, '/') = '\0';
    char plist[PATH_MAX];
    int size = snprintf(plist, sizeof(plist), "%s/Info.plist", resolved);
    if (size > 0 && size < (int)sizeof(plist) && path_is_file(plist)) strcpy(g_app_contents, resolved);
}

static void init_paths(void) {
    locate_app_contents();
    const char *env_repo = getenv("VMIA_REPO");
    if (env_repo && path_is_dir(env_repo)) {
        if (!realpath(env_repo, g_repo_root)) die("invalid VMIA_REPO");
    } else {
        char exe[PATH_MAX], resolved[PATH_MAX];
        uint32_t cap = sizeof(exe);
        if (_NSGetExecutablePath(exe, &cap) || !realpath(exe, resolved))
            die("cannot locate vmia executable");
        char *slash = strrchr(resolved, '/');
        if (slash) *slash = '\0';
        // Walk up to 3 levels looking for the desktop runtime build script.
        char probe[PATH_MAX];
        strcpy(g_repo_root, resolved);
        for (int i = 0; i < 4; ++i) {
            snprintf(probe, sizeof(probe), "%s/runtime/legacy/build.sh", g_repo_root);
            if (path_is_file(probe)) break;
            char *up = strrchr(g_repo_root, '/');
            if (!up || up == g_repo_root) break;
            *up = '\0';
        }
    }

    const char *vh = getenv("VMIA_HOME");
    if (vh && *vh) {
        snprintf(g_state_dir, sizeof(g_state_dir), "%s", vh);
    } else {
        const char *home = getenv("HOME");
        if (!home || !*home) home = "/tmp";
        snprintf(g_state_dir, sizeof(g_state_dir), "%s/.vmia", home);
    }
    snprintf(g_images_dir, sizeof(g_images_dir), "%s/images", g_state_dir);
    snprintf(g_runtimes_dir, sizeof(g_runtimes_dir), "%s/runtimes", g_state_dir);
    snprintf(g_containers_dir, sizeof(g_containers_dir), "%s/containers", g_state_dir);
    mkdir_p(g_images_dir);
    mkdir_p(g_runtimes_dir);
    mkdir_p(g_containers_dir);
}

static int run_wait(char *const argv[], int quiet) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (g_perf_channel >= 0 && argv[1] && !strcmp(argv[1], "run") &&
            fcntl(g_perf_channel, F_SETFD, 0) < 0) _exit(125);
        if (quiet) {
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) {
                dup2(dn, STDOUT_FILENO);
                dup2(dn, STDERR_FILENO);
                close(dn);
            }
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 125;
}

static volatile sig_atomic_t g_winch = 0;

static void on_winch(int sig) {
    (void)sig;
    g_winch = 1;
}

static void write_all_fd(int fd, const unsigned char *buf, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, buf + done, len - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += (size_t)n;
    }
}

// Relay raw input and window size to a private PTY. For desktop sessions the
// instance client owns the host terminal and forwards its signals to the guest.
static int run_wait_pty(char **argv, bool attach_guest) {
    struct winsize ws = {.ws_row = 24, .ws_col = 80};
    ioctl(STDIN_FILENO, TIOCGWINSZ, &ws);

    int master = -1, slave = -1;
    if (openpty(&master, &slave, NULL, NULL, &ws) != 0)
        return run_wait(argv, 0);

    struct termios saved_tio;
    int raw_ok = (tcgetattr(STDIN_FILENO, &saved_tio) == 0);
    if (raw_ok) {
        struct termios raw = saved_tio;
        cfmakeraw(&raw);
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }

    struct sigaction sa = {.sa_handler = on_winch}, old_winch;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGWINCH, &sa, &old_winch);

    pid_t pid = fork();
    if (pid < 0) {
        close(master);
        close(slave);
        if (raw_ok) tcsetattr(STDIN_FILENO, TCSANOW, &saved_tio);
        sigaction(SIGWINCH, &old_winch, NULL);
        return -1;
    }
    if (pid == 0) {
        close(master);
        if (g_perf_channel >= 0 && fcntl(g_perf_channel, F_SETFD, 0) < 0) _exit(125);
        if (attach_guest) {
            if (setsid() < 0 || ioctl(slave, TIOCSCTTY, 0) < 0) {
                perror("vmia: acquire terminal");
                _exit(125);
            }
            argv[2] = "--instance-tty";
        }
        dup2(slave, STDIN_FILENO);
        dup2(slave, STDOUT_FILENO);
        dup2(slave, STDERR_FILENO);
        if (slave > STDERR_FILENO) close(slave);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(slave);

    int stdin_open = 1;
    int child_done = 0;
    int status = 0;
    unsigned char buf[4096];

    for (;;) {
        if (g_winch) {
            g_winch = 0;
            if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0)
                ioctl(master, TIOCSWINSZ, &ws);
        }
        if (!child_done && waitpid(pid, &status, WNOHANG) == pid)
            child_done = 1;

        struct pollfd pfds[2] = {
            {.fd = master, .events = POLLIN},
            {.fd = stdin_open ? STDIN_FILENO : -1, .events = POLLIN},
        };
        int ready = poll(pfds, 2, child_done ? 50 : 100);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready == 0) {
            if (child_done) break;
            continue;
        }
        if (pfds[0].revents & (POLLIN | POLLHUP)) {
            ssize_t n = read(master, buf, sizeof(buf));
            if (n > 0) write_all_fd(STDOUT_FILENO, buf, (size_t)n);
            else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) break;
        }
        if (stdin_open && (pfds[1].revents & (POLLIN | POLLHUP))) {
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) write_all_fd(master, buf, (size_t)n);
            else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) stdin_open = 0;
        }
        if (pfds[0].revents & (POLLERR | POLLNVAL)) break;
    }

    close(master);
    if (!child_done) {
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
    sigaction(SIGWINCH, &old_winch, NULL);
    if (raw_ok) tcsetattr(STDIN_FILENO, TCSANOW, &saved_tio);

    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 125;
}

static int pid_alive(pid_t pid) {
    return pid > 0 && (kill(pid, 0) == 0 || errno == EPERM);
}

// Simple key=value metadata store (zero JSON dependency).
static int meta_read(const char *path, const char *key, char *out, size_t cap) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[PATH_MAX + 64];
    size_t klen = strlen(key);
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (strncmp(line, key, klen) == 0 && line[klen] == '=') {
            snprintf(out, cap, "%s", line + klen + 1);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

typedef struct {
    const char *name;
    const char *rel_path;
    const char *platform;
} BuiltinImage;

static const BuiltinImage k_builtins[] = {
    {"alpine",      "work/runtime-install/final-root",      "linux/arm64"},
    {"alpine:3.21", "work/runtime-install/final-root",      "linux/arm64"},
    {"alpine-cli",  "work/runtime-install/rootfs",          "linux/arm64"},
    {"alpine-min",  "work/mac-linux-smoke/arm64-rootfs",    "linux/arm64"},
    {"alpine-x64",  "work/windows-node/rootfs",             "linux/amd64"},
};

static void sanitize_name(const char *name, char *out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; name[i] && j + 1 < cap; ++i) {
        char c = name[i];
        out[j++] = (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.') ? c : '_';
    }
    out[j] = '\0';
}

static int resolve_image(const char *spec, const char *req_platform, char rootfs_out[PATH_MAX], char plat_out[32]) {
    // 1. Direct directory path?
    char lib_check[PATH_MAX];
    if (path_is_dir(spec)) {
        snprintf(lib_check, sizeof(lib_check), "%s/lib", spec);
        if (path_is_dir(lib_check)) {
            if (!realpath(spec, rootfs_out)) return -1;
            snprintf(plat_out, 32, "%s", req_platform);
            return 0;
        }
    }
    // 2. User-imported/pulled image in ~/.vmia/images/<safe>.meta
    char safe[256], meta[PATH_MAX];
    sanitize_name(spec, safe, sizeof(safe));
    snprintf(meta, sizeof(meta), "%s/%s.meta", g_images_dir, safe);
    if (meta_read(meta, "path", rootfs_out, PATH_MAX) && path_is_dir(rootfs_out)) {
        if (!meta_read(meta, "platform", plat_out, 32))
            snprintf(plat_out, 32, "%s", req_platform);
        return 0;
    }
    // 3. Built-in workspace Alpine images
    if (strcmp(req_platform, "linux/amd64") == 0 &&
        (strcmp(spec, "alpine") == 0 || strcmp(spec, "alpine:latest") == 0)) {
        spec = "alpine-x64";
    }
    for (size_t i = 0; i < sizeof(k_builtins) / sizeof(k_builtins[0]); ++i) {
        if (strcmp(spec, k_builtins[i].name) == 0) {
            snprintf(rootfs_out, PATH_MAX, "%s/%s", g_repo_root, k_builtins[i].rel_path);
            if (path_is_dir(rootfs_out)) {
                snprintf(plat_out, 32, "%s", k_builtins[i].platform);
                return 0;
            }
        }
    }
    return -1;
}

#ifndef VMIA_EMBED_RUNTIME
static int file_newer_than(const char *a, const char *b) {
    struct stat sa, sb;
    if (stat(a, &sa) != 0) return 0;
    if (stat(b, &sb) != 0) return 1;
    return sa.st_mtime > sb.st_mtime;
}
#endif

#ifdef VMIA_EMBED_RUNTIME
static int write_exact_file(const char *path, const unsigned char *data, size_t len, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return -1;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, data + done, len - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return -1; }
        done += (size_t)n;
    }
    if (fchmod(fd, mode) != 0 || close(fd) != 0) return -1;
    return 0;
}
#endif

static void ensure_macos_elfrun(char out[PATH_MAX]) {
    if (*g_app_contents) {
        int size = snprintf(out, PATH_MAX, "%s/Helpers/elfrun", g_app_contents);
        if (size < 0 || size >= PATH_MAX || !path_is_file(out) || access(out, X_OK) != 0)
            die("VMIA.app is missing its elfrun helper");
        return;
    }
#ifdef VMIA_EMBED_RUNTIME
    char dir[PATH_MAX], worker_bin[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/embedded-%s", g_runtimes_dir, VMIA_EMBED_ID);
    snprintf(out, PATH_MAX, "%s/elfrun", dir);
    snprintf(worker_bin, sizeof(worker_bin), "%s/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker", dir);
    if (path_is_file(out) && access(out, X_OK) == 0 && path_is_file(worker_bin) && access(worker_bin, X_OK) == 0)
        return;

    char tmp[PATH_MAX], p[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s/.extract-%d", g_runtimes_dir, (int)getpid());
    removefile(tmp, NULL, REMOVEFILE_RECURSIVE);
    snprintf(p, sizeof(p), "%s/ELFRuntimeWorker.app/Contents/MacOS", tmp);
    if (mkdir_p(p) != 0) die("cannot create embedded runtime dir");
    snprintf(p, sizeof(p), "%s/ELFRuntimeWorker.app/Contents/_CodeSignature", tmp);
    if (mkdir_p(p) != 0) die("cannot create embedded signature dir");

    snprintf(p, sizeof(p), "%s/elfrun", tmp);
    if (write_exact_file(p, embedded_elfrun, embedded_elfrun_len, 0755) != 0) die("extract elfrun failed");
    snprintf(p, sizeof(p), "%s/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker", tmp);
    if (write_exact_file(p, embedded_worker, embedded_worker_len, 0755) != 0) die("extract worker failed");
    snprintf(p, sizeof(p), "%s/ELFRuntimeWorker.app/Contents/Info.plist", tmp);
    if (write_exact_file(p, embedded_info_plist, embedded_info_plist_len, 0644) != 0) die("extract Info.plist failed");
    snprintf(p, sizeof(p), "%s/ELFRuntimeWorker.app/Contents/_CodeSignature/CodeResources", tmp);
    if (write_exact_file(p, embedded_code_resources, embedded_code_resources_len, 0644) != 0)
        die("extract CodeResources failed");

    if (rename(tmp, dir) != 0) {
        removefile(tmp, NULL, REMOVEFILE_RECURSIVE);
        if (!path_is_file(out)) die("cannot install embedded runtime into %s", dir);
    }
    return;
#else
    // 1. Prefer sibling elfrun if next to vmia executable and up-to-date
    char exe[PATH_MAX], resolved[PATH_MAX];
    uint32_t cap = sizeof(exe);
    if (_NSGetExecutablePath(exe, &cap) == 0 && realpath(exe, resolved)) {
        char *slash = strrchr(resolved, '/');
        if (slash) {
            *slash = '\0';
            snprintf(out, PATH_MAX, "%s/elfrun", resolved);
            if (path_is_file(out) && access(out, X_OK) == 0) return;
        }
    }

    // 2. Otherwise build and cache the desktop worker.
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/macos-desktop", g_runtimes_dir);
    snprintf(out, PATH_MAX, "%s/elfrun", dir);

    char build_sh[PATH_MAX];
    snprintf(build_sh, sizeof(build_sh), "%s/runtime/legacy/build.sh", g_repo_root);
    static const char *const sources[] = {
        "runtime/legacy/build.sh",
        "runtime/legacy/core/linux.c",
        "runtime/legacy/macos/worker.c",
        "runtime/legacy/macos/fixed_native.c",
        "runtime/legacy/macos/darwin_guest.c",
        "runtime/legacy/arch/aarch64/shadow_emit.c",
    };
    int needs_build = !path_is_file(out) || access(out, X_OK) != 0;
    for (size_t i = 0; !needs_build && i < sizeof(sources) / sizeof(sources[0]); ++i) {
        char src[PATH_MAX];
        snprintf(src, sizeof(src), "%s/%s", g_repo_root, sources[i]);
        if (file_newer_than(src, out)) needs_build = 1;
    }
    if (!needs_build) return;

    fprintf(stderr, "[vmia] Building universal zero-Python ARM64 runtime...\n");
    setenv("ELFRUN_BUILD_NETWORK", "1", 1);
    char *argv[] = {"sh", build_sh, dir, NULL};
    if (run_wait(argv, 0) != 0 || !path_is_file(out))
        die("failed to build macOS elfrun runtime via %s", build_sh);
#endif
}

// Pack the files needed by the cross-architecture worker on this host.
typedef struct {
    char *guest_name;
    char *host_real;
    char *target;
    uint64_t size;
    uint64_t path_off;
    uint64_t data_off;
    int duplicate_of;
} PackEntry;

static int cmp_pack_entry(const void *a, const void *b) {
    const PackEntry *pa = a, *pb = b;
    return strcmp(pa->guest_name, pb->guest_name);
}

static int pack_rootfs_c(const char *root_dir, const char *archive_path) {
    char root_real[PATH_MAX];
    if (!realpath(root_dir, root_real)) return -1;
    size_t root_len = strlen(root_real);

    const char *folders[] = {"bin", "sbin", "lib", "usr/bin", "usr/sbin", "usr/lib", "usr/share", "etc"};
    PackEntry *entries = NULL;
    size_t count = 0, cap = 0;

    for (size_t f = 0; f < sizeof(folders) / sizeof(folders[0]); ++f) {
        char sub[PATH_MAX];
        snprintf(sub, sizeof(sub), "%s/%s", root_real, folders[f]);
        if (!path_is_dir(sub)) continue;
        char *paths[] = {sub, NULL};
        FTS *fts = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
        if (!fts) continue;
        FTSENT *ent;
        while ((ent = fts_read(fts)) != NULL) {
            if (ent->fts_info != FTS_F && ent->fts_info != FTS_SL) continue;
            char target[PATH_MAX], resolved[PATH_MAX];
            size_t length;
            int link = ent->fts_info == FTS_SL;
            if (link) {
                ssize_t size = readlink(ent->fts_path, target, sizeof(target) - 1);
                if (size <= 0 || (size_t)size >= sizeof(target) - 1) continue;
                target[size] = 0;
                length = (size_t)size + 1;
            } else {
                if (!realpath(ent->fts_path, resolved) || strncmp(resolved, root_real, root_len) ||
                    resolved[root_len] != '/') continue;
                struct stat st;
                if (stat(resolved, &st) || !S_ISREG(st.st_mode)) continue;
                length = (size_t)st.st_size;
            }
            if (strncmp(ent->fts_path, root_real, root_len)) continue;

            if (count == cap) {
                cap = cap ? cap * 2 : 128;
                entries = realloc(entries, cap * sizeof(*entries));
                if (!entries) { fts_close(fts); return -1; }
            }
            entries[count++] = (PackEntry){
                .guest_name = strdup(ent->fts_path + root_len),
                .host_real = link ? NULL : strdup(resolved),
                .target = link ? strdup(target) : NULL,
                .size = length,
                .duplicate_of = -1,
            };
        }
        fts_close(fts);
    }

    qsort(entries, count, sizeof(*entries), cmp_pack_entry);

    uint64_t strings_len = 0;
    for (size_t i = 0; i < count; ++i) strings_len += strlen(entries[i].guest_name) + 1;
    uint64_t path_cursor = 24 + 24 * (uint64_t)count;
    uint64_t pool_end = path_cursor + strings_len;
    uint64_t data_cursor = pool_end;

    for (size_t i = 0; i < count; ++i) {
        entries[i].path_off = path_cursor;
        path_cursor += strlen(entries[i].guest_name) + 1;
        int dup = -1;
        for (size_t j = 0; j < i; ++j) {
            if (entries[i].host_real && entries[j].host_real && entries[j].duplicate_of < 0 &&
                strcmp(entries[j].host_real, entries[i].host_real) == 0) {
                dup = (int)j;
                break;
            }
        }
        if (dup >= 0) {
            entries[i].duplicate_of = dup;
            entries[i].data_off = entries[dup].data_off;
        } else {
            entries[i].data_off = data_cursor;
            data_cursor += entries[i].size;
        }
    }

    FILE *out = fopen(archive_path, "wb");
    if (!out) return -1;
    fwrite(VM_WINDOWS_PACK_V2, 1, 8, out);
    uint64_t hdr[2] = {(uint64_t)count, pool_end};
    fwrite(hdr, sizeof(uint64_t), 2, out);
    for (size_t i = 0; i < count; ++i) {
        uint64_t rec[3] = {entries[i].path_off, entries[i].data_off,
                           entries[i].size | (entries[i].target ? VM_WINDOWS_PACK_LINK : 0)};
        fwrite(rec, sizeof(uint64_t), 3, out);
    }
    for (size_t i = 0; i < count; ++i)
        fwrite(entries[i].guest_name, 1, strlen(entries[i].guest_name) + 1, out);

    unsigned char buf[65536];
    int err = 0;
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].duplicate_of >= 0) continue;
        if (entries[i].target) {
            fwrite(entries[i].target, 1, (size_t)entries[i].size, out);
            continue;
        }
        FILE *in = fopen(entries[i].host_real, "rb");
        if (!in) { err = 1; break; }
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), in)) > 0) fwrite(buf, 1, n, out);
        err = ferror(in);
        fclose(in);
        if (err) break;
    }
    if (ferror(out)) err = 1;
    if (fclose(out) != 0) err = 1;
    for (size_t i = 0; i < count; ++i) {
        free(entries[i].guest_name);
        free(entries[i].host_real);
        free(entries[i].target);
    }
    free(entries);
    return err ? -1 : 0;
}

static void append_sh_quoted(char *dst, size_t cap, const char *s) {
    size_t len = strlen(dst);
    if (len + 2 >= cap) return;
    dst[len++] = '\'';
    for (const char *p = s; *p && len + 5 < cap; ++p) {
        if (*p == '\'') {
            memcpy(dst + len, "'\\''", 4);
            len += 4;
        } else {
            dst[len++] = *p;
        }
    }
    if (len + 2 < cap) dst[len++] = '\'';
    dst[len] = '\0';
}

static void append_str(char *dst, size_t cap, const char *s) {
    size_t len = strlen(dst);
    snprintf(dst + len, cap - len, "%s", s);
}

static void resolve_guest_prog(const char *rootfs, const char *prog, char out[PATH_MAX]) {
    if (prog[0] == '/') {
        snprintf(out, PATH_MAX, "%s", prog);
        return;
    }
    static const char *const prefixes[] = {"/bin", "/usr/bin", "/sbin", "/usr/sbin"};
    for (size_t i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
        char cand[PATH_MAX];
        snprintf(cand, sizeof(cand), "%s%s/%s", rootfs, prefixes[i], prog);
        if (path_exists_or_symlink(cand)) {
            snprintf(out, PATH_MAX, "%s/%s", prefixes[i], prog);
            return;
        }
    }
    snprintf(out, PATH_MAX, "%s", prog);
}

enum { DISPLAY_NONE = 0, DISPLAY_GUI = 1, DISPLAY_XVFB = 2 };

static void build_guest_argv(const char *rootfs, int cmdc, char **cmdv,
                             const char *workdir, int envc, char **envv,
                             int interactive, int display_mode, char **out_argv,
                             char script_buf[16384], char prog_buf[PATH_MAX]) {
    char bash_path[PATH_MAX];
    snprintf(bash_path, sizeof(bash_path), "%s/bin/bash", rootfs);
    int has_bash = path_is_file(bash_path);
    char xw_path[PATH_MAX];
    snprintf(xw_path, sizeof(xw_path), "%s/usr/bin/Xwayland", rootfs);
    int has_xwayland = path_exists_or_symlink(xw_path);
    const char *no_xw = getenv("VMIA_NO_XWAYLAND");
    if (no_xw && strcmp(no_xw, "1") == 0) has_xwayland = 0;

    char *def_cmd[4];
    if (cmdc == 0) {
        if (has_bash) {
            def_cmd[0] = "/bin/bash";
            if (interactive) {
                def_cmd[1] = "--norc";
                def_cmd[2] = "--noprofile";
                cmdc = 3;
            } else {
                cmdc = 1;
            }
        } else {
            def_cmd[0] = "/bin/sh";
            cmdc = 1;
        }
        cmdv = def_cmd;
    }

    resolve_guest_prog(rootfs, cmdv[0], prog_buf);
    int is_shell = (strcmp(prog_buf, "/bin/bash") == 0 || strcmp(prog_buf, "/bin/sh") == 0);
    int needs_wrap = (workdir != NULL) || (envc > 0) || (interactive && is_shell) || (display_mode != DISPLAY_NONE);
    if (!needs_wrap) {
        out_argv[0] = prog_buf;
        for (int i = 1; i < cmdc && i < MAX_ARGS - 1; ++i) out_argv[i] = cmdv[i];
        out_argv[cmdc] = NULL;
        return;
    }

    script_buf[0] = '\0';
    int has_ps1 = 0;
    if (display_mode == DISPLAY_GUI) {
        append_str(script_buf, 16384,
                   "export WAYLAND_DISPLAY=wayland-0 XDG_RUNTIME_DIR=/tmp LIBGL_ALWAYS_SOFTWARE=1 "
                   "GDK_BACKEND=wayland,x11 QT_QPA_PLATFORM=wayland SDL_VIDEODRIVER=wayland; ");
    }
    for (int i = 0; i < envc; ++i) {
        const char *eq = strchr(envv[i], '=');
        if (strncmp(envv[i], "PS1=", 4) == 0) has_ps1 = 1;
        if (eq) {
            char key[256];
            size_t klen = (size_t)(eq - envv[i]);
            if (klen >= sizeof(key)) klen = sizeof(key) - 1;
            memcpy(key, envv[i], klen);
            key[klen] = '\0';
            append_str(script_buf, 16384, "export ");
            append_str(script_buf, 16384, key);
            append_str(script_buf, 16384, "=");
            append_sh_quoted(script_buf, 16384, eq + 1);
            append_str(script_buf, 16384, "; ");
        } else {
            const char *val = getenv(envv[i]);
            if (val) {
                append_str(script_buf, 16384, "export ");
                append_str(script_buf, 16384, envv[i]);
                append_str(script_buf, 16384, "=");
                append_sh_quoted(script_buf, 16384, val);
                append_str(script_buf, 16384, "; ");
            }
        }
    }
    if (interactive && !has_ps1)
        append_str(script_buf, 16384, "export PS1='root@vmia:\\w\\$ '; ");
    if (workdir) {
        append_str(script_buf, 16384, "cd ");
        append_sh_quoted(script_buf, 16384, workdir);
        append_str(script_buf, 16384, "; ");
    }
    int spawn_bg_x = 0;
    if (display_mode == DISPLAY_GUI && has_xwayland) {
        const char *geom = getenv("VMIA_GUI_GEOMETRY");
        if (!geom || !*geom) geom = "1024x768";
        append_str(script_buf, 16384, "mkdir -p /tmp/.X11-unix; Xwayland -ac -noreset -geometry ");
        append_sh_quoted(script_buf, 16384, geom);
        append_str(script_buf, 16384,
                   " :0 >/tmp/.vmia-xwayland.log 2>&1 & _xpid=$!; "
                   "for _i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do "
                   "[ -S /tmp/.X11-unix/X0 ] && break; sleep 0.1; done; "
                   "export DISPLAY=:0; ");
        spawn_bg_x = 1;
    } else if (display_mode == DISPLAY_XVFB) {
        const char *scr = getenv("VMIA_XVFB_SCREEN");
        if (!scr || !*scr) scr = "1024x768x24";
        append_str(script_buf, 16384, "mkdir -p /tmp/.X11-unix /dev/shm; Xvfb :0 -screen 0 ");
        append_sh_quoted(script_buf, 16384, scr);
        append_str(script_buf, 16384,
                   " -fbdir /dev/shm >/tmp/.vmia-xvfb.log 2>&1 & _xpid=$!; "
                   "for _i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do "
                   "[ -S /tmp/.X11-unix/X0 ] && break; sleep 0.1; done; "
                   "export DISPLAY=:0; ");
        spawn_bg_x = 1;
    }
    if (!spawn_bg_x) append_str(script_buf, 16384, "exec ");
    append_sh_quoted(script_buf, 16384, prog_buf);
    for (int i = 1; i < cmdc; ++i) {
        append_str(script_buf, 16384, " ");
        append_sh_quoted(script_buf, 16384, cmdv[i]);
    }
    if (spawn_bg_x) {
        append_str(script_buf, 16384, "; _rc=$?; kill $_xpid 2>/dev/null; exit $_rc");
    }

    out_argv[0] = (strcmp(prog_buf, "/bin/bash") == 0 && has_bash) ? "/bin/bash" : "/bin/sh";
    out_argv[1] = "-c";
    out_argv[2] = script_buf;
    out_argv[3] = NULL;
}

static void configure_container_rootfs(const char *dst_rootfs) {
    // Sync host DNS resolver so `apk`, `curl`, etc. work out of the box inside the container.
    char dst_resolv[PATH_MAX], dst_etc[PATH_MAX];
    snprintf(dst_etc, sizeof(dst_etc), "%s/etc", dst_rootfs);
    snprintf(dst_resolv, sizeof(dst_resolv), "%s/etc/resolv.conf", dst_rootfs);
    if (path_is_dir(dst_etc) && path_is_file("/etc/resolv.conf")) {
        char *rargv[] = {"/bin/cp", "-f", "/etc/resolv.conf", dst_resolv, NULL};
        run_wait(rargv, 1);
    }
    // Ensure /dev/shm and /run/user/0 exist for Xvfb, Wayland, and POSIX shm.
    char dst_shm[PATH_MAX], dst_run[PATH_MAX];
    snprintf(dst_shm, sizeof(dst_shm), "%s/dev/shm", dst_rootfs);
    mkdir_p(dst_shm);
    chmod(dst_shm, 01777);
    snprintf(dst_run, sizeof(dst_run), "%s/run/user/0", dst_rootfs);
    mkdir_p(dst_run);
    chmod(dst_run, 0700);
}

static void clone_container_rootfs(const char *src_rootfs, const char *dst_rootfs) {
    // Use APFS copy-on-write when the source and destination allow it.
    char *cargv[] = {"/bin/cp", "-cR", (char *)src_rootfs, (char *)dst_rootfs, NULL};
    if (run_wait(cargv, 1) != 0) {
        removefile(dst_rootfs, NULL, REMOVEFILE_RECURSIVE);
        char *fb[] = {"/bin/cp", "-a", (char *)src_rootfs, (char *)dst_rootfs, NULL};
        if (run_wait(fb, 0) != 0) die("failed to prepare writable container rootfs from %s", src_rootfs);
    }
    configure_container_rootfs(dst_rootfs);
}

static void extract_tar(const char *tar_path, const char *dest) {
    if (mkdir_p(dest) != 0) die("cannot create extraction directory '%s'", dest);
    // Skip device nodes which are provided by the runtime.
    char *targv[] = {"/usr/bin/tar", "-xf", (char *)tar_path, "-C", (char *)dest, "--exclude", "dev/*", NULL};
    if (run_wait(targv, 0) != 0) die("tar extraction failed for %s", tar_path);
}

static void fetch_alpine_tar(const char *platform, const char *download_dir, char out[PATH_MAX]) {
    int is_x64 = strcmp(platform, "linux/amd64") == 0;
    const char *url = is_x64 ? ALPINE_X64_URL : ALPINE_ARM64_URL;
    const char *archive = is_x64 ? "alpine-minirootfs-3.21.3-x86_64.tar.gz" : "alpine-minirootfs-3.21.3-aarch64.tar.gz";
    snprintf(out, PATH_MAX, "%s/work/mac-linux-smoke/%s", g_repo_root, archive);
    if (path_is_file(out)) {
        fprintf(stderr, "[vmia] Using cached Alpine tarball %s...\n", out);
        return;
    }
    snprintf(out, PATH_MAX, "%s/%s", download_dir, archive);
    fprintf(stderr, "[vmia] Downloading %s...\n", url);
    char *cargv[] = {"/usr/bin/curl", "-fsSL", "-o", out, (char *)url, NULL};
    if (run_wait(cargv, 0) != 0) die("curl download failed");
}

static void prepare_desktop_environment(char rootfs[PATH_MAX], char home[PATH_MAX]) {
    char dir[PATH_MAX], lock_path[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/desktop", g_state_dir);
    snprintf(rootfs, PATH_MAX, "%s/rootfs", dir);
    snprintf(home, PATH_MAX, "%s/home", dir);
    if (mkdir_p(dir) != 0 || (mkdir(home, 0700) != 0 && !path_is_dir(home)))
        die("cannot prepare VMIA desktop data in '%s': %s", dir, strerror(errno));

    if (*g_app_contents) {
        int size = snprintf(rootfs, PATH_MAX, "%s/Resources/Alpine", g_app_contents);
        if (size < 0 || size >= PATH_MAX || !path_is_dir(rootfs)) die("VMIA.app is missing its Alpine rootfs");
        return;
    }

    if (path_is_dir(rootfs)) return;
    snprintf(lock_path, sizeof(lock_path), "%s/bootstrap.lock", dir);
    int lock = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX) != 0)
        die("cannot lock Alpine setup: %s", strerror(errno));

    if (!path_is_dir(rootfs)) {
        char staging[PATH_MAX], staged_root[PATH_MAX];
        snprintf(staging, sizeof(staging), "%s/.bootstrap", dir);
        if (removefile(staging, NULL, REMOVEFILE_RECURSIVE) != 0 && errno != ENOENT)
            die("cannot clear incomplete Alpine setup: %s", strerror(errno));
        if (mkdir(staging, 0700) != 0) die("cannot stage Alpine setup: %s", strerror(errno));
        snprintf(staged_root, sizeof(staged_root), "%s/rootfs", staging);

        char base[PATH_MAX], platform[32];
        int have_base = resolve_image("alpine", "linux/arm64", base, platform) == 0 &&
                        strcmp(platform, "linux/arm64") == 0;
        if (have_base) {
            clone_container_rootfs(base, staged_root);
        } else {
            char archive[PATH_MAX];
            fetch_alpine_tar("linux/arm64", staging, archive);
            extract_tar(archive, staged_root);
            configure_container_rootfs(staged_root);
        }
        if (rename(staged_root, rootfs) != 0) die("cannot install Alpine rootfs: %s", strerror(errno));
        removefile(staging, NULL, REMOVEFILE_RECURSIVE);
    }
    close(lock);
}

static pid_t start_instance_daemon(const char *elfrun, const char *rootfs, const char *home, const char *sock,
                                   int detach, int writable_root, int fakeroot, const char *wayland_sock,
                                   const char *gpu_sock, const char *tray_sock, const char *scratch_directory) {
    // Check directory readability upfront so macOS TCC errors (e.g. ~/Documents) give a clear message.
    int probe = open(rootfs, O_RDONLY | O_DIRECTORY);
    if (probe < 0) {
        if (errno == EPERM || errno == EACCES)
            die("cannot open rootfs '%s': %s\n"
                "hint: on macOS, ~/Documents and ~/Desktop are TCC-protected.\n"
                "      Run 'vmia pull alpine' (stores in ~/.vmia/images/) or move your rootfs outside ~/Documents.",
                rootfs, strerror(errno));
        die("cannot open rootfs '%s': %s", rootfs, strerror(errno));
    }
    close(probe);

    pid_t pid = fork();
    if (pid < 0) die("fork failed: %s", strerror(errno));
    if (pid == 0) {
        if (detach) setsid();
        if (writable_root) setenv("ELFRUN_WRITABLE_ROOT", "1", 1);
        else unsetenv("ELFRUN_WRITABLE_ROOT");
        if (fakeroot) setenv("ELFRUN_FAKEROOT", "1", 1);
        if (wayland_sock && *wayland_sock) setenv("ELFRUN_WAYLAND_SOCK", wayland_sock, 1);
        if (gpu_sock && *gpu_sock) setenv("ELFRUN_VIRGL_SOCK", gpu_sock, 1);
        else unsetenv("ELFRUN_VIRGL_SOCK");
        if (tray_sock && *tray_sock) setenv("ELFRUN_TRAY_SOCK", tray_sock, 1);
        else unsetenv("ELFRUN_TRAY_SOCK");
        if (scratch_directory) setenv("ELFRUN_INSTANCE_TMP", scratch_directory, 1);
        else unsetenv("ELFRUN_INSTANCE_TMP");
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            dup2(dn, STDOUT_FILENO);
            close(dn);
        }
        if (home) {
            execl(elfrun, elfrun, "instance", "--rootfs", rootfs, "--home", home, sock, (char *)NULL);
        } else {
            execl(elfrun, elfrun, "instance", "--rootfs", rootfs, sock, (char *)NULL);
        }
        _exit(127);
    }
    for (int i = 0; i < 150; ++i) {
        struct stat st;
        if (stat(sock, &st) == 0) return pid;
        int status = 0;
        if (waitpid(pid, &status, WNOHANG) == pid)
            die("container instance exited prematurely (status %d)", WIFEXITED(status) ? WEXITSTATUS(status) : 125);
        usleep(20000);
    }
    kill(pid, SIGTERM);
    die("timed out waiting for container instance socket");
}

static pid_t start_guest_audio(const char *elfrun, const char *socket, const char *directory) {
    pid_t child = fork();
    if (child < 0) return -1;
    if (!child) {
        int null = open("/dev/null", O_RDONLY);
        if (null >= 0) {
            dup2(null, STDIN_FILENO);
            if (null != STDIN_FILENO) close(null);
        }
        execl(elfrun, elfrun, "run", "--instance", socket, "/bin/sh", "/usr/libexec/vmia-audio-service", (char *)NULL);
        _exit(127);
    }
    char ready[PATH_MAX];
    snprintf(ready, sizeof(ready), "%s/ready", directory);
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        if (!access(ready, F_OK)) return child;
        pid_t exited = waitpid(child, NULL, WNOHANG);
        if (exited > 0 || (exited < 0 && errno != EINTR)) return -1;
        usleep(10000);
    }
    // The instance still owns the member and will reap it at shutdown.
    fprintf(stderr, "vmia: guest audio is still starting\n");
    return child;
}

static void parse_volume(const char *vol, char host_out[PATH_MAX], char guest_out[PATH_MAX], int *ro_out) {
    char host[PATH_MAX];
    if (guest_out) snprintf(guest_out, PATH_MAX, "/root");
    if (ro_out) *ro_out = 0;
    const char *colon = strchr(vol, ':');
    if (colon) {
        size_t n = (size_t)(colon - vol);
        if (n >= sizeof(host)) n = sizeof(host) - 1;
        memcpy(host, vol, n);
        host[n] = '\0';
        const char *rest = colon + 1;
        const char *mode_colon = strchr(rest, ':');
        char guest[PATH_MAX];
        if (mode_colon) {
            size_t gn = (size_t)(mode_colon - rest);
            if (gn >= sizeof(guest)) gn = sizeof(guest) - 1;
            memcpy(guest, rest, gn);
            guest[gn] = '\0';
            if (ro_out && strcmp(mode_colon + 1, "ro") == 0) *ro_out = 1;
        } else {
            snprintf(guest, sizeof(guest), "%s", rest);
        }
        if (guest_out && guest[0]) snprintf(guest_out, PATH_MAX, "%s", guest);
        if (!guest_out && strncmp(guest, "/root", 5) != 0 && strncmp(guest, "/workspace", 10) != 0)
            fprintf(stderr, "[vmia] note: mapping host '%s' to writable /root (requested '%s')\n", host, guest);
    } else {
        snprintf(host, sizeof(host), "%s", vol);
    }
    if (!realpath(host, host_out) || !path_is_dir(host_out))
        die("volume host path is not an existing directory: %s", host);
}

static void to_win_path(const char *posix, char out[PATH_MAX]) {
    size_t j = 0;
    out[j++] = 'Z';
    out[j++] = ':';
    for (size_t i = 0; posix[i] && j + 1 < PATH_MAX; ++i)
        out[j++] = (posix[i] == '/') ? '\\' : posix[i];
    out[j] = '\0';
}

static void append_win_quoted(char *dst, size_t cap, const char *s) {
    int needs_q = (*s == '\0');
    for (const char *p = s; *p; ++p)
        if (*p == ' ' || *p == '\t' || *p == '"') { needs_q = 1; break; }
    if (!needs_q) {
        append_str(dst, cap, s);
        return;
    }
    size_t len = strlen(dst);
    if (len + 2 < cap) dst[len++] = '"';
    for (const char *p = s; *p && len + 3 < cap; ++p) {
        if (*p == '"') { dst[len++] = '\\'; dst[len++] = '"'; }
        else dst[len++] = *p;
    }
    if (len + 2 < cap) dst[len++] = '"';
    dst[len] = '\0';
}

static int run_x64_crossover(const char *rootfs, int cmdc, char **cmdv, int envc, char **envv,
                             const char *workdir, const char *vol, int fakeroot) {
    const char *wine = "/Applications/CrossOver.app/Contents/SharedSupport/CrossOver/bin/wine";
    char bottle_dir[PATH_MAX], bottle_check[PATH_MAX];
    snprintf(bottle_dir, sizeof(bottle_dir), "%s/work/windows-runtime-bottles", g_repo_root);
    snprintf(bottle_check, sizeof(bottle_check), "%s/elfrun-x64", bottle_dir);
    if (!path_is_file(wine) || !path_is_dir(bottle_check))
        die("CrossOver bottle 'elfrun-x64' not found for --platform linux/amd64");

    char out_dir[PATH_MAX], exe[PATH_MAX];
    snprintf(out_dir, sizeof(out_dir), "%s/win-x64-shadow-v3", g_runtimes_dir);
    snprintf(exe, sizeof(exe), "%s/elfrun-shadow-engine-test.exe", out_dir);
    if (!path_is_file(exe)) {
        char bundled_zig[PATH_MAX], build_sh[PATH_MAX];
        const char *zig = getenv("ZIG");
        if (!zig || !*zig) {
            snprintf(bundled_zig, sizeof(bundled_zig), "%s/work/windows-runtime-tools/zig-aarch64-macos-0.15.2/zig", g_repo_root);
            zig = path_is_file(bundled_zig) ? bundled_zig : "zig";
        }
        snprintf(build_sh, sizeof(build_sh), "%s/runtime/legacy/windows/build_x86_64_shadow.sh", g_repo_root);
        fprintf(stderr, "[vmia] Building x86-64 Windows Route B shadow worker (zero Python)...\n");
        char *bargv[] = {"sh", build_sh, out_dir, "--zig", (char *)zig, "--engine-test", NULL};
        if (run_wait(bargv, 0) != 0) die("failed to build x86-64 shadow worker");
    }

    // Simple FNV-1a hash of rootfs path for cached pack name
    uint64_t h = 1469598103934665603ULL;
    for (const char *p = rootfs; *p; ++p) h = (h ^ (unsigned char)*p) * 1099511628211ULL;
    char pack[PATH_MAX];
    snprintf(pack, sizeof(pack), "%s/rootfs-%016llx.bin", out_dir, (unsigned long long)h);
    if (!path_is_file(pack)) {
        fprintf(stderr, "[vmia] Packing x86-64 rootfs (pure C)...\n");
        char staged_pack[PATH_MAX];
        snprintf(staged_pack, sizeof(staged_pack), "%s.XXXXXX", pack);
        int fd = mkstemp(staged_pack);
        if (fd < 0) die("cannot stage x86-64 rootfs pack: %s", strerror(errno));
        close(fd);
        if (pack_rootfs_c(rootfs, staged_pack) != 0 || rename(staged_pack, pack) != 0) {
            unlink(staged_pack);
            die("failed to pack x86-64 rootfs");
        }
    }

    char *def_sh = "/bin/sh";
    if (cmdc == 0) { cmdc = 1; cmdv = &def_sh; }

    char prog[PATH_MAX];
    resolve_guest_prog(rootfs, cmdv[0], prog);
    char cur[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s%s", rootfs, prog);
    if (!path_exists_or_symlink(cur)) die("binary '%s' not found inside x86-64 rootfs %s", prog, rootfs);
    for (int depth = 0; depth < 8; ++depth) {
        struct stat lst;
        if (lstat(cur, &lst) != 0 || !S_ISLNK(lst.st_mode)) break;
        char lb[PATH_MAX];
        ssize_t n = readlink(cur, lb, sizeof(lb) - 1);
        if (n <= 0) break;
        lb[n] = '\0';
        char next[PATH_MAX];
        if (lb[0] == '/') snprintf(next, sizeof(next), "%s%s", rootfs, lb);
        else {
            char *sl = strrchr(cur, '/');
            if (sl) *sl = '\0';
            snprintf(next, sizeof(next), "%s/%s", cur, lb);
        }
        snprintf(cur, sizeof(cur), "%s", next);
    }
    char real_bin[PATH_MAX], interp[PATH_MAX], w_pack[PATH_MAX], w_interp[PATH_MAX], w_bin[PATH_MAX];
    if (!realpath(cur, real_bin) || !path_is_file(real_bin))
        die("binary '%s' target '%s' not found", prog, cur);
    snprintf(interp, sizeof(interp), "%s/lib/ld-musl-x86_64.so.1", rootfs);
    to_win_path(pack, w_pack);
    to_win_path(interp, w_interp);
    to_win_path(real_bin, w_bin);

    char cmdline[16384] = "run --rootfs ";
    append_win_quoted(cmdline, sizeof(cmdline), w_pack);
    append_str(cmdline, sizeof(cmdline), " --interp /lib/ld-musl-x86_64.so.1 ");
    append_win_quoted(cmdline, sizeof(cmdline), w_interp);
    append_str(cmdline, sizeof(cmdline), " --argv0 ");
    append_win_quoted(cmdline, sizeof(cmdline), prog);
    append_str(cmdline, sizeof(cmdline), " ");
    append_win_quoted(cmdline, sizeof(cmdline), w_bin);
    for (int i = 1; i < cmdc; ++i) {
        append_str(cmdline, sizeof(cmdline), " ");
        append_win_quoted(cmdline, sizeof(cmdline), cmdv[i]);
    }

    setenv("CX_BOTTLE_PATH", bottle_dir, 1);
    setenv("WINEDEBUG", "-all", 1);
    if (fakeroot) setenv("ELFRUN_FAKEROOT", "1", 1);
    if (vol) {
        char host_dir[PATH_MAX], guest_dir[PATH_MAX], w_host[PATH_MAX], mspec[PATH_MAX * 2 + 16];
        int ro = 0;
        parse_volume(vol, host_dir, guest_dir, &ro);
        to_win_path(host_dir, w_host);
        snprintf(mspec, sizeof(mspec), "%s=%s%s", guest_dir, w_host, ro ? ":ro" : "");
        setenv("ELFRUN_MOUNT", mspec, 1);
    }
    for (int i = 0; i < envc; ++i) {
        const char *eq = strchr(envv[i], '=');
        if (eq) {
            char k[256];
            size_t n = (size_t)(eq - envv[i]);
            if (n >= sizeof(k)) n = sizeof(k) - 1;
            memcpy(k, envv[i], n);
            k[n] = '\0';
            setenv(k, eq + 1, 1);
        }
    }
    if (workdir)
        fprintf(stderr, "[vmia] note: --workdir '%s' is advisory in x86-64 single-process mode\n", workdir);

    char *wargv[] = {(char *)wine, "--bottle", "elfrun-x64", "--no-quotes", exe, cmdline, NULL};
    return run_wait(wargv, 0);
}

typedef struct {
    char **run_argv;
    int use_pty;
    bool attach_guest;
    CocoaDisplay *disp;
    int rc;
    int snapshot_mode;
    char *checkpoint_control;
    const char *audio_directory;
    const char *audio_control;
    MacAudio *audio;
    pid_t audio_process;
    int gtk_control;
} GuiRunnerArgs;

static volatile sig_atomic_t desktop_save_requested;

static void desktop_save_signal(int signal) {
    (void)signal;
    desktop_save_requested = 1;
}

static pid_t launch_desktop_member(char *const argv[]) {
    pid_t pid = fork();
    if (!pid) {
        execv(argv[0], argv);
        _exit(127);
    }
    return pid;
}

static pid_t launch_desktop_udev(char *elfrun, char *socket) {
    char *daemon[] = {elfrun, "run", "--instance", socket, "/usr/libexec/vmia-udev-session", "--daemon", NULL};
    pid_t child = launch_desktop_member(daemon);
    if (child < 0) return -1;
    char *ready[] = {elfrun, "run", "--instance", socket, "/bin/sh", "-c",
                     "i=0; while [ ! -S /run/udev/control ]; do "
                     "[ \"$i\" -lt 100 ] || exit 1; sleep 0.05; i=$((i + 1)); done", NULL};
    if (run_wait(ready, 0)) return -1;
    return child;
}

static int stop_desktop_udev(char *elfrun, char *socket, pid_t daemon) {
    char *stop[] = {elfrun, "run", "--instance", socket, "/sbin/udevadm", "control", "--timeout=5", "--exit", NULL};
    if (run_wait(stop, 0)) return 1;
    while (waitpid(daemon, NULL, 0) < 0 && errno == EINTR) {}
    return 0;
}

static int start_checkpoint_audio(GuiRunnerArgs *g) {
    if (!g->audio_directory || g->audio) return 0;
    g->audio = mac_audio_start(g->audio_directory, g->audio_control);
    if (!g->audio) return 1;
    g->audio_process = start_guest_audio(g->run_argv[0], g->checkpoint_control, g->audio_directory);
    if (g->audio_process > 0) return 0;
    mac_audio_stop(g->audio);
    g->audio = NULL;
    return 1;
}

static int stop_checkpoint_audio(GuiRunnerArgs *g) {
    if (!g->audio) return 0;
    char *stop[] = {g->run_argv[0], "run", "--instance", g->checkpoint_control, "/bin/sh", "-ec",
                    "export PULSE_SERVER=unix:/tmp/.vmia-audio/native; "
                    "playback=$(pactl list short sink-inputs); capture=$(pactl list short source-outputs); "
                    "[ -z \"$playback$capture\" ] || exit 2; pactl exit", NULL};
    int result = run_wait(stop, 0);
    if (result == 2) {
        fputs("vmia: stop desktop playback and recording before saving the checkpoint\n", stderr);
        return 1;
    }
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        pid_t child = waitpid(g->audio_process, NULL, WNOHANG);
        if (child == g->audio_process) {
            g->audio_process = 0;
            mac_audio_stop(g->audio);
            g->audio = NULL;
            return 0;
        }
        if (child < 0 && errno != EINTR) break;
        usleep(10000);
    }
    fputs("vmia: guest audio did not shut down before the checkpoint\n", stderr);
    return 1;
}

static bool gtk_checkpoint_marker(int directory, const char *name) {
    struct stat status;
    return directory >= 0 && !fstatat(directory, name, &status, AT_SYMLINK_NOFOLLOW) && S_ISREG(status.st_mode);
}

static int make_gtk_checkpoint_marker(int directory, const char *name) {
    int fd = openat(directory, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    return fd < 0 ? -1 : close(fd);
}

static void release_gtk_checkpoint(GuiRunnerArgs *g) {
    if (g->gtk_control >= 0) (void)unlinkat(g->gtk_control, VMIA_GTK_CAPTURE, 0);
}

static int park_gtk_checkpoint(GuiRunnerArgs *g) {
    int directory = g->gtk_control;
    if (!gtk_checkpoint_marker(directory, VMIA_GTK_LOADED)) return 0;
    if (gtk_checkpoint_marker(directory, VMIA_GTK_PARKED) ||
        make_gtk_checkpoint_marker(directory, VMIA_GTK_CAPTURE)) return 1;
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        if (gtk_checkpoint_marker(directory, VMIA_GTK_PARKED)) return 0;
        usleep(10000);
    }
    fputs("vmia: GTK did not reach its desktop checkpoint pause\n", stderr);
    return 1;
}

static int capture_desktop(GuiRunnerArgs *g, pid_t *daemon, pid_t guest) {
    char *elfrun = g->run_argv[0], *socket = g->checkpoint_control;
    char *camera[] = {elfrun, "run", "--instance", socket, "/bin/sh", "-c", "test ! -e /dev/video0", NULL};
    if (run_wait(camera, 1)) {
        fputs("vmia: detach the camera before saving the desktop\n", stderr);
        return 0;
    }
    if (stop_checkpoint_audio(g)) return 0;
    if (park_gtk_checkpoint(g)) return 1;
    if (stop_desktop_udev(elfrun, socket, *daemon)) return 1;
    *daemon = -1;
    char *cleanup[] = {elfrun, "run", "--instance", socket, "/bin/rm", "-f", "/run/udev/control", NULL};
    if (run_wait(cleanup, 0)) return 1;
    return kill(guest, SIGUSR2) ? 1 : 0;
}

static int run_checkpoint_desktop(GuiRunnerArgs *g) {
    char *elfrun = g->run_argv[0], *socket = g->checkpoint_control;
    pid_t daemon = g->snapshot_mode == 1 ? launch_desktop_udev(elfrun, socket) : -1;
    if (g->snapshot_mode == 1 && (daemon < 0 || start_checkpoint_audio(g))) return 125;
    pid_t guest = launch_desktop_member(g->run_argv);
    if (guest < 0) return 125;
    char *restored[] = {elfrun, "instance-restored", socket, NULL};
    char *rejected[] = {elfrun, "instance-capture-rejected", socket, NULL};
    unsigned waits = 0;
    for (;;) {
        int status;
        pid_t done = waitpid(guest, &status, WNOHANG);
        if (done == guest) {
            if (daemon > 0) (void)stop_desktop_udev(elfrun, socket, daemon);
            return WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 125;
        }
        if (done < 0 && errno != EINTR) return 125;
        if (g->snapshot_mode == 1 && desktop_save_requested && daemon >= 0) {
            desktop_save_requested = 0;
            if (capture_desktop(g, &daemon, guest)) {
                fputs("vmia: could not request a desktop checkpoint\n", stderr);
                if (daemon < 0) daemon = launch_desktop_udev(elfrun, socket);
                if (daemon < 0 || start_checkpoint_audio(g)) return 125;
                release_gtk_checkpoint(g);
            }
        }
        if (g->snapshot_mode == 1 && daemon < 0 && !run_wait(rejected, 1)) {
            daemon = launch_desktop_udev(elfrun, socket);
            if (daemon < 0 || start_checkpoint_audio(g)) return 125;
            release_gtk_checkpoint(g);
        }
        if (g->snapshot_mode == 2 && daemon < 0) {
            if (!run_wait(restored, 1)) {
                daemon = launch_desktop_udev(elfrun, socket);
                if (daemon < 0 || start_checkpoint_audio(g)) return 125;
                release_gtk_checkpoint(g);
            } else if (++waits >= 500) return 125;
        }
        usleep(20000);
    }
}

static void *wayland_thread_fn(void *arg) {
    wayland_compositor_run((WaylandCompositor *)arg);
    return NULL;
}

static void *gui_runner_thread_fn(void *arg) {
    GuiRunnerArgs *g = arg;
    if (g->snapshot_mode) g->rc = run_checkpoint_desktop(g);
    else g->rc = g->use_pty ? run_wait_pty(g->run_argv, g->attach_guest) : run_wait(g->run_argv, 0);
    cocoa_display_stop(g->disp);
    return NULL;
}

static MacVirgl *active_gpu;

static void stop_gpu(void) {
    mac_virgl_destroy(active_gpu);
    active_gpu = NULL;
}

static int gpu_control_fd(const char *arg) {
    char *end;
    errno = 0;
    long value = strtol(arg, &end, 10);
    if (errno || !*arg || *end || value < 3 || value > INT_MAX)
        die("--gpu-control-fd requires an inherited descriptor");
    int fd = (int)value, type = 0, no_sigpipe = 1;
    socklen_t size = sizeof(type);
    struct sockaddr_storage peer;
    socklen_t peer_size = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) || type != SOCK_DGRAM ||
        getpeername(fd, (struct sockaddr *)&peer, &peer_size) || peer.ss_family != AF_UNIX ||
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe)) ||
        fcntl(fd, F_SETFD, FD_CLOEXEC))
        die("--gpu-control-fd requires a connected UNIX datagram socket");
    return fd;
}

static int cmd_run(int argc, char **argv, bool desktop) {
    int interactive = 0, tty = 0, detach = 0, fakeroot = 0, display_mode = DISPLAY_NONE;
    const char *name = NULL, *workdir = NULL, *platform = "linux/arm64", *vol = NULL;
    char *envs[MAX_ENVS];
    int envc = 0;
    bool bundled_desktop = desktop && *g_app_contents;
    bool use_gpu = false;
    bool direct_gpu = false;
    bool recover_gpu = false;
    bool recover_gpu_crashes = false;
    int control_fd = -1;
    int snapshot_mode = 0;
    char *snapshot = NULL;

    int i = 0;
    if (desktop) {
        fakeroot = 1;
        workdir = "/root";
        if (i < argc && strcmp(argv[i], "--gui") == 0) { display_mode = DISPLAY_GUI; ++i; }
        if (i < argc && (!strcmp(argv[i], "--gpu") || !strcmp(argv[i], "--gpu-direct"))) {
            direct_gpu = !strcmp(argv[i], "--gpu-direct");
            use_gpu = true;
            display_mode = DISPLAY_GUI;
            ++i;
        }
        if (use_gpu && i + 1 < argc && !strcmp(argv[i], "--gpu-control-fd")) {
            control_fd = gpu_control_fd(argv[i + 1]);
            i += 2;
        }
        if (i + 1 < argc && (!strcmp(argv[i], "--checkpoint") || !strcmp(argv[i], "--restore"))) {
            if (!bundled_desktop || use_gpu) die("a desktop checkpoint requires the bundled software Wayland session");
            snapshot_mode = !strcmp(argv[i], "--checkpoint") ? 1 : 2;
            snapshot = argv[i + 1];
            display_mode = DISPLAY_GUI;
            envs[envc++] = "QT_WAYLAND_RECONNECT=1";
            i += 2;
        }
        if (i < argc && strcmp(argv[i], "--") == 0) ++i;
        else if (i < argc && argv[i][0] == '-') die("unknown shell option: %s", argv[i]);
    }
    while (!desktop && i < argc && argv[i][0] == '-') {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0) { ++i; break; }
        if (strcmp(arg, "--rm") == 0) { ++i; continue; }
        if (strcmp(arg, "--fakeroot") == 0) { fakeroot = 1; ++i; continue; }
        if (strcmp(arg, "--gui") == 0) { display_mode = DISPLAY_GUI; ++i; continue; }
        if (strcmp(arg, "--xvfb") == 0) { display_mode = DISPLAY_XVFB; ++i; continue; }
        if (strcmp(arg, "-d") == 0 || strcmp(arg, "--detach") == 0) { detach = 1; ++i; continue; }
        if (strcmp(arg, "-i") == 0 || strcmp(arg, "--interactive") == 0) { interactive = 1; ++i; continue; }
        if (strcmp(arg, "-t") == 0 || strcmp(arg, "--tty") == 0) { tty = 1; ++i; continue; }
        if (strcmp(arg, "-it") == 0 || strcmp(arg, "-ti") == 0) { interactive = tty = 1; ++i; continue; }
        if ((strcmp(arg, "--name") == 0) && i + 1 < argc) { name = argv[i + 1]; i += 2; continue; }
        if ((strcmp(arg, "-w") == 0 || strcmp(arg, "--workdir") == 0) && i + 1 < argc) { workdir = argv[i + 1]; i += 2; continue; }
        if ((strcmp(arg, "-v") == 0 || strcmp(arg, "--volume") == 0) && i + 1 < argc) { vol = argv[i + 1]; i += 2; continue; }
        if ((strcmp(arg, "-e") == 0 || strcmp(arg, "--env") == 0) && i + 1 < argc) {
            if (envc < MAX_ENVS) envs[envc++] = argv[i + 1];
            i += 2;
            continue;
        }
        if (strcmp(arg, "--platform") == 0 && i + 1 < argc) { platform = argv[i + 1]; i += 2; continue; }
        die("unknown run option: %s", arg);
    }
    const char *image = NULL;
    if (!desktop) {
        if (i >= argc) die("usage: vmia run [OPTIONS] IMAGE [COMMAND [ARG...]]");
        image = argv[i++];
    }
    int cmdc = argc - i;
    char **cmdv = argv + i;
    if (snapshot_mode && (snapshot_mode == 1 ? cmdc == 0 : cmdc != 0))
        die("pass a guest command when capturing a desktop checkpoint");

    if (g_perf_channel >= 0 && (detach || strcmp(platform, "linux/arm64")))
        die("perf requires a foreground linux/arm64 session");
    char renderer[PATH_MAX];
    if (use_gpu) {
        int size = snprintf(renderer, sizeof(renderer), "%s/Helpers/virgl_test_server", g_app_contents);
        if (!bundled_desktop || size < 0 || size >= (int)sizeof(renderer) || access(renderer, X_OK))
            die("--gpu requires a VMIA.app built with the GPU renderer");
        envs[envc++] = "GALLIUM_DRIVER=virpipe";
        envs[envc++] = "VTEST_SOCKET_NAME=/tmp/vmia-virgl";
        char plugin[PATH_MAX];
        int plugin_size = snprintf(plugin, sizeof(plugin),
            "%s/Resources/Alpine/opt/vmia-qt-gpu/plugins/generic/libvmia-gpu-recovery.so", g_app_contents);
        bool has_plugin = plugin_size > 0 && plugin_size < (int)sizeof(plugin) && path_is_file(plugin);
        char mesa[PATH_MAX], recovery_marker[PATH_MAX];
        int mesa_size = snprintf(mesa, sizeof(mesa), "%s/Resources/Alpine/opt/vmia-iosurface/lib/libEGL.so.1",
                                 g_app_contents);
        int marker_size = snprintf(recovery_marker, sizeof(recovery_marker),
                                   "%s/Resources/Alpine/opt/vmia-iosurface/virgl-recovery", g_app_contents);
        bool has_mesa = mesa_size > 0 && mesa_size < (int)sizeof(mesa) && path_is_file(mesa);
        recover_gpu_crashes = has_plugin && has_mesa && marker_size > 0 &&
                             marker_size < (int)sizeof(recovery_marker) && path_is_file(recovery_marker);
        recover_gpu = has_plugin && (control_fd >= 0 || recover_gpu_crashes);
        if (recover_gpu) {
            envs[envc++] = "QT_PLUGIN_PATH=/opt/vmia-qt-gpu/plugins";
            envs[envc++] = "QT_QPA_GENERIC_PLUGINS=vmia-gpu-recovery";
        }
        if (getenv("VMIA_GPU_RECOVERY_TRACE")) envs[envc++] = "VMIA_GPU_RECOVERY_TRACE=1";
        if (direct_gpu) {
            if (!has_mesa) die("--gpu-direct requires the IOSurface Mesa driver in the bundled Alpine rootfs");
            envs[envc++] = "VMIA_GPU_DIRECT=1";
        }
        if (direct_gpu || recover_gpu_crashes)
            envs[envc++] = "LD_LIBRARY_PATH=/opt/vmia-iosurface/lib";
    }
    char rootfs[PATH_MAX], home_dir[PATH_MAX], plat[32];
    if (desktop) {
        prepare_desktop_environment(rootfs, home_dir);
    } else {
        if (resolve_image(image, platform, rootfs, plat) != 0)
            die("unknown image or rootfs '%s'. Run './vmia images' or './vmia pull alpine'.", image);
        if (strcmp(plat, "linux/amd64") == 0 && g_perf_channel >= 0)
            die("perf requires a linux/arm64 image");
        if (strcmp(plat, "linux/amd64") == 0)
            return run_x64_crossover(rootfs, cmdc, cmdv, envc, envs, workdir, vol, fakeroot);
    }
    if (snapshot_mode) {
        char udev[PATH_MAX];
        int length = snprintf(udev, sizeof(udev), "%s/usr/libexec/vmia-udev-session", rootfs);
        if (length < 0 || length >= (int)sizeof(udev) || access(udev, X_OK))
            die("desktop checkpoint requires a bundle with eudev and the shared Darwin worker");
        if (snapshot_mode == 1) {
            struct sigaction action = {.sa_handler = desktop_save_signal};
            sigemptyset(&action.sa_mask);
            if (sigaction(SIGUSR2, &action, NULL)) die("cannot install desktop checkpoint signal");
        }
    }

    char elfrun[PATH_MAX];
    ensure_macos_elfrun(elfrun);

    char cname[128];
    if (name) snprintf(cname, sizeof(cname), "%s", name);
    else snprintf(cname, sizeof(cname), "vmia-%d-%ld", (int)getpid(), (long)(time(NULL) % 100000));

    int temp_home = 0;
    if (vol) {
        parse_volume(vol, home_dir, NULL, NULL);
    } else if (detach) {
        snprintf(home_dir, sizeof(home_dir), "%s/%s.home", g_containers_dir, cname);
        mkdir_p(home_dir);
    } else if (!desktop) {
        snprintf(home_dir, sizeof(home_dir), "/private/tmp/vmia-home.XXXXXX");
        if (!mkdtemp(home_dir)) die("mkdtemp home failed");
        temp_home = 1;
    }

    char sock_dir[PATH_MAX];
    snprintf(sock_dir, sizeof(sock_dir), "/private/tmp/vmia.XXXXXX");
    if (!mkdtemp(sock_dir)) die("mkdtemp sock failed");
    char sock[PATH_MAX];
    snprintf(sock, sizeof(sock), "%s/c.sock", sock_dir);

    if (detach) {
        if (display_mode == DISPLAY_GUI)
            die("--gui cannot be combined with -d (native macOS windows require a foreground session)");
        char mp[PATH_MAX], old_pid[32];
        snprintf(mp, sizeof(mp), "%s/%s.meta", g_containers_dir, cname);
        if (meta_read(mp, "pid", old_pid, sizeof(old_pid)) && pid_alive((pid_t)atoi(old_pid))) {
            removefile(sock_dir, NULL, REMOVEFILE_RECURSIVE);
            die("container '%s' is already running", cname);
        }
        char layer_dir[PATH_MAX];
        snprintf(layer_dir, sizeof(layer_dir), "%s/%s.rootfs", g_containers_dir, cname);
        if (!path_is_dir(layer_dir)) clone_container_rootfs(rootfs, layer_dir);
        pid_t pid = start_instance_daemon(elfrun, layer_dir, home_dir, sock, 1, 1, fakeroot, NULL, NULL, NULL, NULL);
        FILE *f = fopen(mp, "w");
        if (!f) die("cannot write container metadata");
        fprintf(f, "name=%s\nimage=%s\nrootfs=%s\nplatform=%s\nelfrun=%s\nhome=%s\nsock=%s\nsock_dir=%s\npid=%d\nfakeroot=%d\n",
                cname, image, layer_dir, plat, elfrun, home_dir, sock, sock_dir, (int)pid, fakeroot);
        fclose(f);
        printf("%s\n", cname);
        return 0;
    }

    char layer_parent[PATH_MAX] = "", layer_dir[PATH_MAX];
    const char *session_rootfs = rootfs;
    if (!desktop) {
        snprintf(layer_parent, sizeof(layer_parent), "/private/tmp/vmia-layer.XXXXXX");
        if (!mkdtemp(layer_parent)) die("mkdtemp layer failed");
        snprintf(layer_dir, sizeof(layer_dir), "%s/root", layer_parent);
        clone_container_rootfs(rootfs, layer_dir);
        session_rootfs = layer_dir;
    }

    bool auto_tty = cmdc == 0 || (desktop && display_mode == DISPLAY_NONE);
    int is_tty = interactive || tty || (auto_tty && isatty(STDIN_FILENO));
    char *login_shell[] = {"/bin/sh", "-l"};
    if (desktop && cmdc == 0) {
        cmdc = 2;
        cmdv = login_shell;
    }
    char gtk_module[PATH_MAX];
    bool gtk_checkpoint = snapshot_mode &&
        snprintf(gtk_module, sizeof(gtk_module), "%s" VMIA_GTK_MODULE, session_rootfs) < (int)sizeof(gtk_module) &&
        !access(gtk_module, R_OK);
    if (gtk_checkpoint && snapshot_mode == 1) {
        envs[envc++] = "GTK_MODULES=" VMIA_GTK_MODULE;
        envs[envc++] = "LD_PRELOAD=" VMIA_GTK_MODULE;
    }
    char *guest_argv[MAX_ARGS];
    char script_buf[16384];
    char prog_buf[PATH_MAX];
    build_guest_argv(session_rootfs, cmdc, cmdv, workdir, envc, envs, is_tty, display_mode, guest_argv, script_buf, prog_buf);

    char wl_sock[PATH_MAX] = "", gpu_sock[PATH_MAX] = "", frameworks[PATH_MAX];
    char audio_service[PATH_MAX], scratch_directory[PATH_MAX], audio_directory[PATH_MAX], audio_control[PATH_MAX];
    snprintf(audio_service, sizeof(audio_service), "%s/usr/libexec/vmia-audio-service", session_rootfs);
    bool have_audio = bundled_desktop && !access(audio_service, X_OK);
    if (have_audio || gtk_checkpoint) {
        snprintf(scratch_directory, sizeof(scratch_directory), "%s/tmp", sock_dir);
        if (mkdir(scratch_directory, 0700)) die("cannot create instance scratch directory: %s", strerror(errno));
    }
    int gtk_control = -1;
    if (gtk_checkpoint) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/" VMIA_GTK_CHECKPOINT_DIRECTORY, scratch_directory) >= (int)sizeof(path) ||
            mkdir(path, 0700) || (gtk_control = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
            die("cannot create instance GTK checkpoint directory: %s", strerror(errno));
        if (snapshot_mode == 2 &&
            (make_gtk_checkpoint_marker(gtk_control, VMIA_GTK_CAPTURE) ||
             make_gtk_checkpoint_marker(gtk_control, VMIA_GTK_RESTORE)))
            die("cannot park the restored GTK display: %s", strerror(errno));
    }
    if (have_audio) {
        snprintf(audio_directory, sizeof(audio_directory), "%s/tmp/.vmia-audio", sock_dir);
        snprintf(audio_control, sizeof(audio_control), "%s/" MAC_AUDIO_CONTROL_DIRECTORY, sock_dir);
        if (mkdir(audio_directory, 0700) || mkdir(audio_control, 0700))
            die("cannot create instance audio directory: %s", strerror(errno));
    }
    if (use_gpu) {
        snprintf(gpu_sock, sizeof(gpu_sock), "%s/gpu.sock", sock_dir);
        snprintf(frameworks, sizeof(frameworks), "%s/Frameworks", g_app_contents);
        active_gpu = mac_virgl_create(renderer, frameworks, gpu_sock, direct_gpu);
        if (!active_gpu || atexit(stop_gpu)) die("cannot initialize GPU renderer");
        int error = mac_virgl_attach(active_gpu);
        if (error) die("cannot start bundled GPU renderer: %s", strerror(error));
    }
    CocoaDisplay *cocoa = NULL;
    void *tray = NULL;
    char tray_sock[128] = "";
    WaylandCompositor *wl_comp = NULL;
    pthread_t wl_tid;
    int wl_started = 0;
    if (display_mode == DISPLAY_GUI) {
        snprintf(wl_sock, sizeof(wl_sock), "%s/wl-0.sock", sock_dir);
        cocoa = cocoa_display_create();
        if (!cocoa) die("failed to initialize macOS Cocoa display");
        char helper[PATH_MAX], dbus[PATH_MAX];
        int nhelper = snprintf(helper, sizeof(helper), "%s/usr/libexec/vmia-tray", session_rootfs);
        int ndbus = snprintf(dbus, sizeof(dbus), "%s/usr/bin/dbus-run-session", session_rootfs);
        if (!snapshot_mode && nhelper > 0 && nhelper < (int)sizeof(helper) && !access(helper, X_OK) &&
            ndbus > 0 && ndbus < (int)sizeof(dbus) && !access(dbus, X_OK)) {
            int size = snprintf(tray_sock, sizeof(tray_sock), "%s/tray.sock", sock_dir);
            if (size <= 0 || size >= (int)sizeof(tray_sock) || !(tray = cocoa_tray_start(tray_sock)))
                die("failed to start macOS tray bridge");
        }
        if (direct_gpu) mac_virgl_set_display(active_gpu, cocoa);
        if (cocoa_display_configure_file_drop(cocoa, session_rootfs, bundled_desktop ? home_dir : NULL) != 0)
            fprintf(stderr, "[vmia] cannot prepare guest file drop directory: %s\n", strerror(errno));
        cocoa_display_configure_file_export(cocoa, sock);
        HostDisplayHal hal = cocoa_display_hal(cocoa);
        wl_comp = wayland_compositor_create(wl_sock, &hal);
        if (!wl_comp) die("failed to start host Wayland compositor at %s", wl_sock);
        if (recover_gpu) {
            wayland_compositor_enable_gpu_lifecycle(wl_comp);
            mac_virgl_set_compositor(active_gpu, wl_comp, recover_gpu_crashes);
        }
        if (g_perf_recording) {
            HostResizeTrace trace = {.ctx = g_perf_recording, .emit = perf_recording_resize};
            cocoa_display_set_resize_trace(cocoa, trace);
            wayland_compositor_set_resize_trace(wl_comp, trace);
        }
        HostDisplayCallbacks cb;
        wayland_compositor_callbacks(wl_comp, &cb);
        cocoa_display_set_callbacks(cocoa, &cb);
        if (pthread_create(&wl_tid, NULL, wayland_thread_fn, wl_comp) != 0)
            die("failed to spawn Wayland compositor thread");
        wl_started = 1;
    }

    pid_t srv = start_instance_daemon(elfrun, session_rootfs, home_dir, sock, 0, !bundled_desktop, fakeroot,
                                      display_mode == DISPLAY_GUI ? wl_sock : NULL, use_gpu ? gpu_sock : NULL,
                                      tray ? tray_sock : NULL, have_audio || gtk_checkpoint ? scratch_directory : NULL);
    MacAudio *audio = have_audio && !snapshot_mode ? mac_audio_start(audio_directory, audio_control) : NULL;
    pid_t audio_process = audio ? start_guest_audio(elfrun, sock, audio_directory) : -1;
    if (have_audio && !snapshot_mode && audio_process < 0)
        fputs("vmia: could not start guest audio\n", stderr);
    if (control_fd >= 0 || recover_gpu_crashes) {
        int error = mac_virgl_start_control(active_gpu, control_fd);
        if (error) die("cannot start GPU controller: %s", strerror(error));
    }
    char *run_argv[MAX_ARGS + 11];
    run_argv[0] = elfrun;
    run_argv[1] = "run";
    run_argv[2] = "--instance";
    run_argv[3] = sock;
    int k = 4;
    char udev_session[PATH_MAX];
    int udev_length = snprintf(udev_session, sizeof(udev_session), "%s/usr/libexec/vmia-udev-session", session_rootfs);
    if (!snapshot_mode && bundled_desktop && display_mode == DISPLAY_GUI && udev_length > 0 &&
        udev_length < (int)sizeof(udev_session) && !access(udev_session, X_OK))
        run_argv[k++] = "/usr/libexec/vmia-udev-session";
    if (tray) {
        run_argv[k++] = "/usr/bin/dbus-run-session";
        run_argv[k++] = "--";
        run_argv[k++] = "/usr/libexec/vmia-tray";
    }
    if (snapshot_mode) {
        run_argv[1] = snapshot_mode == 1 ? "checkpoint" : "restore";
        run_argv[k++] = snapshot;
        if (snapshot_mode == 1) run_argv[k++] = "--";
    }
    if (snapshot_mode != 2)
        for (int j = 0; j < MAX_ARGS && guest_argv[j]; ++j) run_argv[k++] = guest_argv[j];
    run_argv[k] = NULL;

    int rc;
    if (display_mode == DISPLAY_GUI) {
        GuiRunnerArgs g = {
            .run_argv = run_argv,
            .use_pty = (is_tty && isatty(STDIN_FILENO)),
            .attach_guest = desktop,
            .disp = cocoa,
            .rc = 0,
            .snapshot_mode = snapshot_mode,
            .checkpoint_control = sock,
            .audio_directory = have_audio && snapshot_mode ? audio_directory : NULL,
            .audio_control = have_audio && snapshot_mode ? audio_control : NULL,
            .gtk_control = gtk_control,
        };
        pthread_t runner_tid;
        if (pthread_create(&runner_tid, NULL, gui_runner_thread_fn, &g) != 0)
            die("failed to spawn guest runner thread");
        cocoa_display_run(cocoa);
        pthread_join(runner_tid, NULL);
        cocoa_display_drain_file_drops(cocoa);
        rc = g.rc;
        if (snapshot_mode) {
            audio = g.audio;
            audio_process = g.audio_process;
        }
    } else {
        rc = (is_tty && isatty(STDIN_FILENO)) ? run_wait_pty(run_argv, desktop) : run_wait(run_argv, 0);
    }

    mac_audio_stop(audio);
    if (gtk_control >= 0) close(gtk_control);
    char *stop_argv[] = {elfrun, "instance-stop", sock, NULL};
    run_wait(stop_argv, 1);
    int st;
    waitpid(srv, &st, 0);
    if (audio_process > 0)
        while (waitpid(audio_process, NULL, 0) < 0 && errno == EINTR) {}
    if (use_gpu) stop_gpu();
    if (wl_started) {
        wayland_compositor_stop(wl_comp);
        pthread_join(wl_tid, NULL);
    }
    if (wl_comp) wayland_compositor_destroy(wl_comp);
    if (tray) cocoa_tray_stop(tray);
    if (cocoa) cocoa_display_destroy(cocoa);
    removefile(sock_dir, NULL, REMOVEFILE_RECURSIVE);
    if (layer_parent[0]) removefile(layer_parent, NULL, REMOVEFILE_RECURSIVE);
    if (temp_home) removefile(home_dir, NULL, REMOVEFILE_RECURSIVE);
    return rc;
}

static int cmd_exec(int argc, char **argv) {
    int interactive = 0, tty = 0;
    const char *workdir = NULL;
    char *envs[MAX_ENVS];
    int envc = 0;

    int i = 0;
    while (i < argc && argv[i][0] == '-') {
        const char *arg = argv[i];
        if (strcmp(arg, "-i") == 0 || strcmp(arg, "--interactive") == 0) { interactive = 1; ++i; continue; }
        if (strcmp(arg, "-t") == 0 || strcmp(arg, "--tty") == 0) { tty = 1; ++i; continue; }
        if (strcmp(arg, "-it") == 0 || strcmp(arg, "-ti") == 0) { interactive = tty = 1; ++i; continue; }
        if ((strcmp(arg, "-w") == 0 || strcmp(arg, "--workdir") == 0) && i + 1 < argc) { workdir = argv[i + 1]; i += 2; continue; }
        if ((strcmp(arg, "-e") == 0 || strcmp(arg, "--env") == 0) && i + 1 < argc) {
            if (envc < MAX_ENVS) envs[envc++] = argv[i + 1];
            i += 2;
            continue;
        }
        die("unknown exec option: %s", arg);
    }
    if (i >= argc) die("usage: vmia exec [OPTIONS] CONTAINER COMMAND [ARG...]");
    const char *cname = argv[i++];
    int cmdc = argc - i;
    char **cmdv = argv + i;

    char mp[PATH_MAX], rootfs[PATH_MAX], elfrun[PATH_MAX], sock[PATH_MAX], pid_s[32];
    snprintf(mp, sizeof(mp), "%s/%s.meta", g_containers_dir, cname);
    if (!meta_read(mp, "rootfs", rootfs, sizeof(rootfs)) ||
        !meta_read(mp, "elfrun", elfrun, sizeof(elfrun)) ||
        !meta_read(mp, "sock", sock, sizeof(sock)) ||
        !meta_read(mp, "pid", pid_s, sizeof(pid_s)))
        die("no such container: '%s'", cname);
    if (!pid_alive((pid_t)atoi(pid_s)) || !path_exists_or_symlink(sock))
        die("container '%s' is not running", cname);

    char *guest_argv[MAX_ARGS];
    char script_buf[16384];
    char prog_buf[PATH_MAX];
    build_guest_argv(rootfs, cmdc, cmdv, workdir, envc, envs, interactive || tty, DISPLAY_NONE, guest_argv, script_buf, prog_buf);

    char *run_argv[MAX_ARGS + 4];
    run_argv[0] = elfrun;
    run_argv[1] = "run";
    run_argv[2] = "--instance";
    run_argv[3] = sock;
    int k = 4;
    for (int j = 0; guest_argv[j] && k < MAX_ARGS + 3; ++j) run_argv[k++] = guest_argv[j];
    run_argv[k] = NULL;
    return ((interactive || tty) && isatty(STDIN_FILENO)) ? run_wait_pty(run_argv, false) : run_wait(run_argv, 0);
}

static int cmd_ps(int argc, char **argv) {
    int show_all = (argc > 0 && (strcmp(argv[0], "-a") == 0 || strcmp(argv[0], "--all") == 0));
    printf("%-18s %-14s %-12s %-8s %-8s %s\n", "NAME", "IMAGE", "PLATFORM", "STATUS", "PID", "HOME (/root)");
    DIR *d = opendir(g_containers_dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t n = strlen(de->d_name);
        if (n < 6 || strcmp(de->d_name + n - 5, ".meta") != 0) continue;
        char mp[PATH_MAX];
        snprintf(mp, sizeof(mp), "%s/%s", g_containers_dir, de->d_name);
        char name[128] = "", img[128] = "", plat[32] = "linux/arm64", pid_s[32] = "0", sock[PATH_MAX] = "", home[PATH_MAX] = "-";
        meta_read(mp, "name", name, sizeof(name));
        meta_read(mp, "image", img, sizeof(img));
        meta_read(mp, "platform", plat, sizeof(plat));
        meta_read(mp, "pid", pid_s, sizeof(pid_s));
        meta_read(mp, "sock", sock, sizeof(sock));
        meta_read(mp, "home", home, sizeof(home));
        int alive = pid_alive((pid_t)atoi(pid_s)) && path_exists_or_symlink(sock);
        if (!alive && !show_all) continue;
        printf("%-18s %-14s %-12s %-8s %-8s %s\n", name, img, plat, alive ? "Up" : "Exited", pid_s, home);
    }
    closedir(d);
    return 0;
}

static void stop_one(const char *cname) {
    char mp[PATH_MAX], elfrun[PATH_MAX], sock[PATH_MAX], sock_dir[PATH_MAX], pid_s[32];
    snprintf(mp, sizeof(mp), "%s/%s.meta", g_containers_dir, cname);
    if (!meta_read(mp, "pid", pid_s, sizeof(pid_s))) {
        fprintf(stderr, "vmia: no such container '%s'\n", cname);
        return;
    }
    if (meta_read(mp, "elfrun", elfrun, sizeof(elfrun)) && meta_read(mp, "sock", sock, sizeof(sock)) &&
        path_exists_or_symlink(sock)) {
        char *sargv[] = {elfrun, "instance-stop", sock, NULL};
        run_wait(sargv, 1);
    }
    pid_t pid = (pid_t)atoi(pid_s);
    if (pid_alive(pid)) kill(pid, SIGTERM);
    if (meta_read(mp, "sock_dir", sock_dir, sizeof(sock_dir)) && *sock_dir)
        removefile(sock_dir, NULL, REMOVEFILE_RECURSIVE);
    printf("%s\n", cname);
}

static int cmd_stop(int argc, char **argv) {
    if (argc < 1) die("usage: vmia stop CONTAINER [CONTAINER...]");
    for (int i = 0; i < argc; ++i) stop_one(argv[i]);
    return 0;
}

static int cmd_rm(int argc, char **argv) {
    int force = 0, i = 0;
    if (argc > 0 && (strcmp(argv[0], "-f") == 0 || strcmp(argv[0], "--force") == 0)) { force = 1; i = 1; }
    if (i >= argc) die("usage: vmia rm [-f] CONTAINER [CONTAINER...]");
    for (; i < argc; ++i) {
        char mp[PATH_MAX], pid_s[32], home[PATH_MAX];
        snprintf(mp, sizeof(mp), "%s/%s.meta", g_containers_dir, argv[i]);
        if (!meta_read(mp, "pid", pid_s, sizeof(pid_s))) {
            fprintf(stderr, "vmia: no such container '%s'\n", argv[i]);
            continue;
        }
        if (pid_alive((pid_t)atoi(pid_s))) {
            if (!force) die("container '%s' is running; stop it first or pass -f", argv[i]);
            stop_one(argv[i]);
        }
        char layer[PATH_MAX];
        if (meta_read(mp, "rootfs", layer, sizeof(layer)) && strncmp(layer, g_containers_dir, strlen(g_containers_dir)) == 0)
            removefile(layer, NULL, REMOVEFILE_RECURSIVE);
        if (meta_read(mp, "home", home, sizeof(home)) && strncmp(home, g_containers_dir, strlen(g_containers_dir)) == 0)
            removefile(home, NULL, REMOVEFILE_RECURSIVE);
        unlink(mp);
        printf("%s\n", argv[i]);
    }
    return 0;
}

static int cmd_images(void) {
    printf("%-16s %-12s %-10s %s\n", "REPOSITORY", "PLATFORM", "SHELL", "PATH");
    for (size_t i = 0; i < sizeof(k_builtins) / sizeof(k_builtins[0]); ++i) {
        char p[PATH_MAX], b[PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", g_repo_root, k_builtins[i].rel_path);
        if (!path_is_dir(p)) continue;
        snprintf(b, sizeof(b), "%s/bin/bash", p);
        printf("%-16s %-12s %-10s %s\n", k_builtins[i].name, k_builtins[i].platform,
               path_is_file(b) ? "/bin/bash" : "/bin/sh", p);
    }
    DIR *d = opendir(g_images_dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        size_t n = strlen(de->d_name);
        if (n < 6 || strcmp(de->d_name + n - 5, ".meta") != 0) continue;
        char mp[PATH_MAX], name[128] = "", path[PATH_MAX] = "", plat[32] = "linux/arm64", b[PATH_MAX];
        snprintf(mp, sizeof(mp), "%s/%s", g_images_dir, de->d_name);
        if (!meta_read(mp, "name", name, sizeof(name)) || !meta_read(mp, "path", path, sizeof(path))) continue;
        meta_read(mp, "platform", plat, sizeof(plat));
        if (!path_is_dir(path)) continue;
        snprintf(b, sizeof(b), "%s/bin/bash", path);
        printf("%-16s %-12s %-10s %s\n", name, plat, path_is_file(b) ? "/bin/bash" : "/bin/sh", path);
    }
    closedir(d);
    return 0;
}

static void register_image(const char *name, const char *path, const char *platform) {
    char safe[256], mp[PATH_MAX];
    sanitize_name(name, safe, sizeof(safe));
    snprintf(mp, sizeof(mp), "%s/%s.meta", g_images_dir, safe);
    FILE *f = fopen(mp, "w");
    if (!f) die("cannot write image metadata");
    fprintf(f, "name=%s\npath=%s\nplatform=%s\n", name, path, platform);
    fclose(f);
}

static int cmd_import(int argc, char **argv) {
    const char *platform = "linux/arm64";
    int i = 0;
    if (argc >= 2 && strcmp(argv[0], "--platform") == 0) { platform = argv[1]; i = 2; }
    if (argc - i != 2) die("usage: vmia import [--platform linux/arm64|linux/amd64] SOURCE NAME");
    const char *src = argv[i], *name = argv[i + 1];
    char resolved[PATH_MAX];
    if (!realpath(src, resolved)) die("source not found: %s", src);
    char target[PATH_MAX];
    if (path_is_dir(resolved)) {
        snprintf(target, sizeof(target), "%s", resolved);
    } else if (path_is_file(resolved)) {
        char safe[256];
        sanitize_name(name, safe, sizeof(safe));
        snprintf(target, sizeof(target), "%s/%s", g_images_dir, safe);
        removefile(target, NULL, REMOVEFILE_RECURSIVE);
        fprintf(stderr, "[vmia] Extracting %s -> %s...\n", resolved, target);
        extract_tar(resolved, target);
    } else {
        die("unsupported source: %s", src);
    }
    register_image(name, target, platform);
    printf("Imported image '%s' (%s) -> %s\n", name, platform, target);
    return 0;
}

static int cmd_pull(int argc, char **argv) {
    const char *platform = "linux/arm64";
    int i = 0;
    if (argc >= 2 && strcmp(argv[0], "--platform") == 0) { platform = argv[1]; i = 2; }
    const char *name = (i < argc) ? argv[i] : "alpine-mini";

    char tar_src[PATH_MAX];
    fetch_alpine_tar(platform, g_state_dir, tar_src);

    char safe[256], dest[PATH_MAX];
    sanitize_name(name, safe, sizeof(safe));
    snprintf(dest, sizeof(dest), "%s/%s", g_images_dir, safe);
    removefile(dest, NULL, REMOVEFILE_RECURSIVE);
    extract_tar(tar_src, dest);
    if (strcmp(platform, "linux/arm64") == 0) {
        // Best-effort install Alpine GNU bash + readline + ncurses-libs directly from Alpine 3.21 CDN (.apk is tar.gz)
        static const char *const apks[] = {
            "https://dl-cdn.alpinelinux.org/alpine/v3.21/main/aarch64/ncurses-terminfo-base-6.5_p20241006-r3.apk",
            "https://dl-cdn.alpinelinux.org/alpine/v3.21/main/aarch64/libncursesw-6.5_p20241006-r3.apk",
            "https://dl-cdn.alpinelinux.org/alpine/v3.21/main/aarch64/readline-8.2.13-r0.apk",
            "https://dl-cdn.alpinelinux.org/alpine/v3.21/main/aarch64/bash-5.2.37-r0.apk",
        };
        int all_ok = 1;
        for (size_t k = 0; k < sizeof(apks) / sizeof(apks[0]); ++k) {
            char apk_tmp[PATH_MAX];
            snprintf(apk_tmp, sizeof(apk_tmp), "%s/.apk-%zu.tar.gz", g_state_dir, k);
            char *cargv[] = {"/usr/bin/curl", "-fsSL", "--connect-timeout", "5", "-o", apk_tmp, (char *)apks[k], NULL};
            if (run_wait(cargv, 1) == 0) {
                char *targv[] = {"/usr/bin/tar", "-xzf", apk_tmp, "-C", dest,
                                 "--exclude", ".PKGINFO", "--exclude", ".SIGN.*", "--exclude", ".pre-*", "--exclude", ".post-*", NULL};
                if (run_wait(targv, 1) != 0) all_ok = 0;
            } else {
                all_ok = 0;
            }
            unlink(apk_tmp);
        }
        if (all_ok) fprintf(stderr, "[vmia] Included Alpine GNU Bash 5.2 in '%s'\n", name);
    }
    register_image(name, dest, platform);
    printf("Pulled '%s' (%s) -> %s\n", name, platform, dest);
    return 0;
}

static int cmd_commit(int argc, char **argv) {
    if (argc != 2) die("usage: vmia commit CONTAINER NEW_IMAGE");
    const char *cname = argv[0], *new_image = argv[1];
    char mp[PATH_MAX], rootfs[PATH_MAX], plat[32] = "linux/arm64";
    snprintf(mp, sizeof(mp), "%s/%s.meta", g_containers_dir, cname);
    if (!meta_read(mp, "rootfs", rootfs, sizeof(rootfs)) || !path_is_dir(rootfs))
        die("no such container or missing rootfs layer: '%s'", cname);
    meta_read(mp, "platform", plat, sizeof(plat));

    char safe[256], dest[PATH_MAX];
    sanitize_name(new_image, safe, sizeof(safe));
    snprintf(dest, sizeof(dest), "%s/%s", g_images_dir, safe);
    removefile(dest, NULL, REMOVEFILE_RECURSIVE);
    clone_container_rootfs(rootfs, dest);
    register_image(new_image, dest, plat);
    printf("Committed '%s' -> image '%s' (%s) at %s\n", cname, new_image, plat, dest);
    return 0;
}

static int cmd_screenshot(int argc, char **argv) {
    if (argc < 1 || argc > 2) die("usage: vmia screenshot CONTAINER|XWD_FILE [OUT.png]");
    const char *src = argv[0];
    const char *out_png = argc == 2 ? argv[1] : "screenshot.png";
    char xwd_path[PATH_MAX];
    if (path_is_file(src)) {
        snprintf(xwd_path, sizeof(xwd_path), "%s", src);
    } else {
        char mp[PATH_MAX], rootfs[PATH_MAX];
        snprintf(mp, sizeof(mp), "%s/%s.meta", g_containers_dir, src);
        if (!meta_read(mp, "rootfs", rootfs, sizeof(rootfs)) || !path_is_dir(rootfs))
            die("no such container or XWD file: '%s'", src);
        snprintf(xwd_path, sizeof(xwd_path), "%s/dev/shm/Xvfb_screen0", rootfs);
        if (!path_is_file(xwd_path))
            die("framebuffer not found at %s (start Xvfb with '-fbdir /dev/shm')", xwd_path);
    }
    if (cocoa_xwd_to_png(xwd_path, out_png) != 0)
        die("failed to convert Xvfb framebuffer '%s' to PNG '%s'", xwd_path, out_png);
    printf("Saved screenshot: %s\n", out_png);
    return 0;
}

static int cmd_perf(int argc, char **argv) {
    const char *usage = "Usage: vmia perf -o TRACE.jsonl {shell|run|exec} [OPTIONS] [ARGS...]\n";
    if (argc == 1 && (!strcmp(argv[0], "-h") || !strcmp(argv[0], "--help"))) {
        fputs(usage, stdout);
        return 0;
    }
    if (argc < 3 || (strcmp(argv[0], "-o") && strcmp(argv[0], "--output")) ||
        (strcmp(argv[2], "shell") && strcmp(argv[2], "run") && strcmp(argv[2], "exec"))) {
        fputs(usage, stderr);
        return 2;
    }
    PerfRecording recording = {0};
    int error = perf_recording_start(&recording, argv[1]);
    if (error) die("cannot record perf trace '%s': %s", argv[1], strerror(error));
    g_perf_channel = recording.worker_channel;
    g_perf_recording = &recording;
    char descriptor[32];
    snprintf(descriptor, sizeof(descriptor), "%d", g_perf_channel);
    if (setenv(VMIA_PERF_CHANNEL_ENV, descriptor, 1) != 0)
        die("cannot configure perf channel: %s", strerror(errno));
    int status = !strcmp(argv[2], "exec") ? cmd_exec(argc - 3, argv + 3) :
                 cmd_run(argc - 3, argv + 3, !strcmp(argv[2], "shell"));
    error = perf_recording_stop(&recording);
    if (error) {
        fprintf(stderr, "vmia: perf trace '%s' is incomplete: %s\n", argv[1], strerror(error));
        return status ? status : 1;
    }
    return status;
}

static void usage(void) {
    fprintf(stderr,
            "vmia: Linux shell and containers on an Alpine rootfs\n\n"
            "Usage:\n"
            "  vmia\n"
            "  vmia shell [--gui|--gpu|--gpu-direct] [--gpu-control-fd FD] [--] [COMMAND [ARG...]]\n"
            "  vmia shell --checkpoint SNAPSHOT COMMAND [ARG...]\n"
            "  vmia shell --restore SNAPSHOT\n"
            "  vmia audio devices\n"
            "  vmia audio --instance SOCKET status\n"
            "  vmia audio --instance SOCKET {attach|detach} {input|output|all}\n"
            "  vmia audio --instance SOCKET select {input|output} {default|ID}\n"
            "  vmia compile --template VMIA_ELF_OR_EXE --rootfs PAYLOAD -o NEW_FILE\n"
            "  vmia images\n"
            "  vmia run [-it] [--rm] [-d] [--fakeroot] [--gui|--xvfb] [--name NAME] [-v HOST:GUEST[:ro|rw]] [-w DIR] [-e K=V] [--platform linux/arm64|linux/amd64] IMAGE [CMD...]\n"
            "  vmia exec [-it] [-w DIR] [-e K=V] CONTAINER CMD [ARG...]\n"
            "  vmia perf -o TRACE.jsonl {shell|run|exec} [OPTIONS] [ARGS...]\n"
            "  vmia screenshot CONTAINER|XWD_FILE [OUT.png]\n"
            "  vmia commit CONTAINER NEW_IMAGE\n"
            "  vmia ps [-a]\n"
            "  vmia stop CONTAINER [CONTAINER...]\n"
            "  vmia rm [-f] CONTAINER [CONTAINER...]\n"
            "  vmia pull [--platform linux/arm64|linux/amd64] [NAME]\n"
            "  vmia import [--platform linux/arm64|linux/amd64] SOURCE NAME\n");
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "audio"))
        return mac_audio_command(argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "compile")) {
        char path[PATH_MAX];
        uint32_t length = sizeof(path);
        const char *self = _NSGetExecutablePath(path, &length) == 0 ? path : argv[0];
        return vmia_compile(argc - 2, argv + 2, self);
    }
    if (argc >= 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        usage();
        return 0;
    }
    init_paths();
    if (*g_app_contents && (argc < 2 || (argc == 2 && !strncmp(argv[1], "-psn_", 5)))) {
        char snapshot[PATH_MAX];
        int opened = cocoa_launch_snapshot(snapshot, sizeof(snapshot));
        if (opened < 0) return 2;
        if (opened) {
            char *restore[] = {"--restore", snapshot};
            return cmd_run(2, restore, true);
        }
        char *launcher[] = {"--gui", "/bin/sh", "-c",
            (": ${DBUS_SESSION_BUS_ADDRESS:=disabled:}; "
             "export DBUS_SESSION_BUS_ADDRESS GIO_USE_VFS=local; exec /usr/bin/thunar /root")};
        return cmd_run((int)(sizeof(launcher) / sizeof(*launcher)), launcher, true);
    }
    if (argc < 2) return cmd_run(0, argv + argc, true);
    const char *sub = argv[1];
    if (strcmp(sub, "shell") == 0) return cmd_run(argc - 2, argv + 2, true);
    if (strcmp(sub, "run") == 0) return cmd_run(argc - 2, argv + 2, false);
    if (strcmp(sub, "exec") == 0) return cmd_exec(argc - 2, argv + 2);
    if (strcmp(sub, "perf") == 0) return cmd_perf(argc - 2, argv + 2);
    if (strcmp(sub, "screenshot") == 0) return cmd_screenshot(argc - 2, argv + 2);
    if (strcmp(sub, "commit") == 0) return cmd_commit(argc - 2, argv + 2);
    if (strcmp(sub, "ps") == 0) return cmd_ps(argc - 2, argv + 2);
    if (strcmp(sub, "stop") == 0) return cmd_stop(argc - 2, argv + 2);
    if (strcmp(sub, "rm") == 0) return cmd_rm(argc - 2, argv + 2);
    if (strcmp(sub, "images") == 0) return cmd_images();
    if (strcmp(sub, "import") == 0) return cmd_import(argc - 2, argv + 2);
    if (strcmp(sub, "pull") == 0) return cmd_pull(argc - 2, argv + 2);
    fprintf(stderr, "vmia: unknown subcommand '%s'\n", sub);
    usage();
    return 2;
}
