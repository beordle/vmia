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
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <util.h>

#include "../display/wayland.h"
#include "../display/display_cocoa.h"

#ifdef VMIA_EMBED_RUNTIME
#include "embedded_runtime.h"
#endif

enum { MAX_ARGS = 512, MAX_ENVS = 128 };

static char g_repo_root[PATH_MAX];
static char g_state_dir[PATH_MAX];
static char g_images_dir[PATH_MAX];
static char g_runtimes_dir[PATH_MAX];
static char g_containers_dir[PATH_MAX];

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

static void init_paths(void) {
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
        // Walk up to 3 levels looking for runtime/build.sh
        char probe[PATH_MAX];
        strcpy(g_repo_root, resolved);
        for (int i = 0; i < 4; ++i) {
            snprintf(probe, sizeof(probe), "%s/runtime/build.sh", g_repo_root);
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

// Docker-style PTY proxy: gives the sandboxed container an isolated PTY slave so the
// worker's separate process group never gets SIGTTIN/SIGTTOU from the host controlling TTY,
// and forwards raw keystrokes (Backspace, arrows, Tab, Ctrl-C) + SIGWINCH cleanly.
static int run_wait_pty(char *const argv[]) {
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

    // 2. Otherwise build universal zero-Python elfrun once into ~/.vmia/runtimes/macos-universal
    char dir[PATH_MAX];
    snprintf(dir, sizeof(dir), "%s/macos-universal", g_runtimes_dir);
    snprintf(out, PATH_MAX, "%s/elfrun", dir);

    char build_sh[PATH_MAX];
    snprintf(build_sh, sizeof(build_sh), "%s/runtime/build.sh", g_repo_root);
    static const char *const sources[] = {
        "runtime/build.sh",
        "runtime/core/linux.c",
        "runtime/macos/worker.c",
        "runtime/macos/fixed_native.c",
        "runtime/macos/darwin_guest.c",
        "runtime/arch/aarch64/shadow_emit.c",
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

// The guest's libraries and configuration as an ELFROOT2 image (core/fs/imagefs.h), as
// windows/build.py pack_rootfs makes it: directories, regular files and symbolic links keep their
// modes, links stay links wherever they point, and hard links share one copy of their data.
typedef struct {
    char *guest_name;
    char *host_path; // a regular file's, else NULL
    char *target;    // a symbolic link's, else NULL
    uint32_t mode;
    uint64_t size;   // of the data: the file's contents or the link's target
    dev_t dev;
    ino_t ino;
    int linked;      // a regular file with more than one name
    int duplicate;   // shares the data of an earlier entry
    uint64_t path_off;
    uint64_t data_off;
} PackEntry;

static int cmp_pack_entry(const void *a, const void *b) {
    const PackEntry *pa = a, *pb = b;
    return strcmp(pa->guest_name, pb->guest_name);
}

// Adds what `ent` names, if it is a directory, a regular file or a symbolic link. Returns -1 when
// out of memory.
static int pack_add(PackEntry **entries, size_t *count, size_t *cap, const FTSENT *ent, size_t root_len) {
    const struct stat *st = ent->fts_statp;
    PackEntry entry = {.mode = (uint32_t)st->st_mode, .dev = st->st_dev, .ino = st->st_ino};
    if (ent->fts_info == FTS_F) {
        if (!(entry.host_path = strdup(ent->fts_path))) return -1;
        entry.size = (uint64_t)st->st_size;
        entry.linked = st->st_nlink > 1;
    } else if (ent->fts_info == FTS_SL || ent->fts_info == FTS_SLNONE) {
        char target[PATH_MAX];
        ssize_t n = readlink(ent->fts_path, target, sizeof(target) - 1);
        if (n <= 0) return 0;
        target[n] = '\0';
        if (!(entry.target = strdup(target))) return -1;
        entry.size = (uint64_t)n;
    } else if (ent->fts_info != FTS_D) {
        return 0;
    }
    entry.guest_name = strdup(ent->fts_path + root_len);
    if (entry.guest_name && *count == *cap) {
        size_t grown_cap = *cap ? *cap * 2 : 128;
        PackEntry *grown = realloc(*entries, grown_cap * sizeof(**entries));
        if (grown) {
            *entries = grown;
            *cap = grown_cap;
        }
    }
    if (!entry.guest_name || *count == *cap) {
        free(entry.guest_name);
        free(entry.host_path);
        free(entry.target);
        return -1;
    }
    (*entries)[(*count)++] = entry;
    return 0;
}

static int pack_write(FILE *out, PackEntry *entries, size_t count) {
    qsort(entries, count, sizeof(*entries), cmp_pack_entry);
    uint64_t path_cursor = 24 + 32 * (uint64_t)count;
    uint64_t pool_end = path_cursor;
    for (size_t i = 0; i < count; ++i) pool_end += strlen(entries[i].guest_name) + 1;
    uint64_t data_cursor = pool_end;
    for (size_t i = 0; i < count; ++i) {
        entries[i].path_off = path_cursor;
        path_cursor += strlen(entries[i].guest_name) + 1;
        entries[i].data_off = data_cursor;
        for (size_t j = 0; entries[i].linked && !entries[i].duplicate && j < i; ++j) {
            if (entries[j].linked && !entries[j].duplicate && entries[j].dev == entries[i].dev &&
                entries[j].ino == entries[i].ino) {
                entries[i].data_off = entries[j].data_off;
                entries[i].duplicate = 1;
            }
        }
        if (!entries[i].duplicate) data_cursor += entries[i].size;
    }

    fwrite("ELFROOT2", 1, 8, out);
    uint64_t hdr[2] = {(uint64_t)count, pool_end};
    fwrite(hdr, sizeof(uint64_t), 2, out);
    for (size_t i = 0; i < count; ++i) {
        uint64_t rec[3] = {entries[i].path_off, entries[i].data_off, entries[i].size};
        uint32_t mode[2] = {entries[i].mode, 0};
        fwrite(rec, sizeof(uint64_t), 3, out);
        fwrite(mode, sizeof(uint32_t), 2, out);
    }
    for (size_t i = 0; i < count; ++i)
        fwrite(entries[i].guest_name, 1, strlen(entries[i].guest_name) + 1, out);

    unsigned char buf[65536];
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].duplicate) continue;
        if (entries[i].target) fwrite(entries[i].target, 1, entries[i].size, out);
        if (!entries[i].host_path) continue;
        FILE *in = fopen(entries[i].host_path, "rb");
        if (!in) return -1;
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), in)) > 0) fwrite(buf, 1, n, out);
        fclose(in);
    }
    return ferror(out) ? -1 : 0;
}

static int pack_rootfs_c(const char *root_dir, const char *archive_path) {
    char root_real[PATH_MAX];
    if (!realpath(root_dir, root_real)) return -1;
    size_t root_len = strlen(root_real);

    const char *folders[] = {"lib", "usr/lib", "etc", "usr/share/icu"};
    PackEntry *entries = NULL;
    size_t count = 0, cap = 0;
    int err = 0;

    for (size_t f = 0; f < sizeof(folders) / sizeof(folders[0]) && !err; ++f) {
        char sub[PATH_MAX];
        snprintf(sub, sizeof(sub), "%s/%s", root_real, folders[f]);
        if (!path_is_dir(sub)) continue;
        char *paths[] = {sub, NULL};
        FTS *fts = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
        if (!fts) continue;
        FTSENT *ent;
        while (!err && (ent = fts_read(fts)) != NULL)
            err = pack_add(&entries, &count, &cap, ent, root_len);
        fts_close(fts);
    }

    FILE *out = err ? NULL : fopen(archive_path, "wb");
    if (out) {
        err = pack_write(out, entries, count);
        if (fclose(out) != 0) err = -1;
    } else {
        err = -1;
    }
    for (size_t i = 0; i < count; ++i) {
        free(entries[i].guest_name);
        free(entries[i].host_path);
        free(entries[i].target);
    }
    free(entries);
    return err;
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

static void clone_container_rootfs(const char *src_rootfs, const char *dst_rootfs) {
    // Use macOS APFS Copy-on-Write (`cp -cR`) for instant zero-space container layer!
    // Falls back to `cp -a` if source and destination are on different filesystems.
    char *cargv[] = {"/bin/cp", "-cR", (char *)src_rootfs, (char *)dst_rootfs, NULL};
    if (run_wait(cargv, 1) != 0) {
        removefile(dst_rootfs, NULL, REMOVEFILE_RECURSIVE);
        char *fb[] = {"/bin/cp", "-a", (char *)src_rootfs, (char *)dst_rootfs, NULL};
        if (run_wait(fb, 0) != 0) die("failed to prepare writable container rootfs from %s", src_rootfs);
    }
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

static pid_t start_instance_daemon(const char *elfrun, const char *rootfs, const char *home, const char *sock,
                                   int detach, int writable_root, int fakeroot, const char *wayland_sock) {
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
        if (fakeroot) setenv("ELFRUN_FAKEROOT", "1", 1);
        if (wayland_sock && *wayland_sock) setenv("ELFRUN_WAYLAND_SOCK", wayland_sock, 1);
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
    snprintf(out_dir, sizeof(out_dir), "%s/win-x64-shadow", g_runtimes_dir);
    snprintf(exe, sizeof(exe), "%s/elfrun-shadow-engine-test.exe", out_dir);
    if (!path_is_file(exe)) {
        char zig[PATH_MAX], build_sh[PATH_MAX];
        snprintf(zig, sizeof(zig), "%s/work/windows-runtime-tools/zig-aarch64-macos-0.15.2/zig", g_repo_root);
        if (!path_is_file(zig)) snprintf(zig, sizeof(zig), "zig");
        snprintf(build_sh, sizeof(build_sh), "%s/runtime/windows/build_x86_64_shadow.sh", g_repo_root);
        fprintf(stderr, "[vmia] Building x86-64 Windows Route B shadow worker (zero Python)...\n");
        char *bargv[] = {"sh", build_sh, out_dir, "--zig", zig, "--engine-test", NULL};
        if (run_wait(bargv, 0) != 0) die("failed to build x86-64 shadow worker");
    }

    // Simple FNV-1a hash of rootfs path for cached pack name
    uint64_t h = 1469598103934665603ULL;
    for (const char *p = rootfs; *p; ++p) h = (h ^ (unsigned char)*p) * 1099511628211ULL;
    char pack[PATH_MAX];
    snprintf(pack, sizeof(pack), "%s/rootfs-%016llx.bin", out_dir, (unsigned long long)h);
    if (!path_is_file(pack)) {
        fprintf(stderr, "[vmia] Packing x86-64 rootfs (pure C)...\n");
        if (pack_rootfs_c(rootfs, pack) != 0) die("failed to pack x86-64 rootfs");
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

    // The guest's environment is the container's, as with the other platforms: PATH, HOME and the
    // -e variables, not this process's own environment, which wine passes on to the launcher. The
    // launcher takes "-e NAME" without a value from that environment, as the other platforms do.
    char cmdline[16384] = "run --env-clear --env PATH=/usr/bin:/bin --env HOME=/root";
    for (int i = 0; i < envc; ++i) {
        append_str(cmdline, sizeof(cmdline), " --env ");
        append_win_quoted(cmdline, sizeof(cmdline), envv[i]);
    }
    if (vol) {
        char host_dir[PATH_MAX], guest_dir[PATH_MAX], w_host[PATH_MAX], mspec[PATH_MAX * 2 + 16];
        int ro = 0;
        parse_volume(vol, host_dir, guest_dir, &ro);
        to_win_path(host_dir, w_host);
        snprintf(mspec, sizeof(mspec), "%s=%s%s", guest_dir, w_host, ro ? ":ro" : "");
        append_str(cmdline, sizeof(cmdline), " --mount ");
        append_win_quoted(cmdline, sizeof(cmdline), mspec);
    }
    append_str(cmdline, sizeof(cmdline), " --rootfs ");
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
    if (workdir)
        fprintf(stderr, "[vmia] note: --workdir '%s' is advisory in x86-64 single-process mode\n", workdir);

    char *wargv[] = {(char *)wine, "--bottle", "elfrun-x64", "--no-quotes", exe, cmdline, NULL};
    return run_wait(wargv, 0);
}

typedef struct {
    char **run_argv;
    int use_pty;
    CocoaDisplay *disp;
    int rc;
} GuiRunnerArgs;

static void *wayland_thread_fn(void *arg) {
    wayland_compositor_run((WaylandCompositor *)arg);
    return NULL;
}

static void *gui_runner_thread_fn(void *arg) {
    GuiRunnerArgs *g = arg;
    g->rc = g->use_pty ? run_wait_pty(g->run_argv) : run_wait(g->run_argv, 0);
    cocoa_display_stop(g->disp);
    return NULL;
}

static int cmd_run(int argc, char **argv) {
    int interactive = 0, tty = 0, detach = 0, fakeroot = 0, display_mode = DISPLAY_NONE;
    const char *name = NULL, *workdir = NULL, *platform = "linux/arm64", *vol = NULL;
    char *envs[MAX_ENVS];
    int envc = 0;

    int i = 0;
    while (i < argc && argv[i][0] == '-') {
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
    if (i >= argc) die("usage: vmia run [OPTIONS] IMAGE [COMMAND [ARG...]]");
    const char *image = argv[i++];
    int cmdc = argc - i;
    char **cmdv = argv + i;

    char rootfs[PATH_MAX], plat[32];
    if (resolve_image(image, platform, rootfs, plat) != 0)
        die("unknown image or rootfs '%s'. Run './vmia images' or './vmia pull alpine'.", image);

    if (strcmp(plat, "linux/amd64") == 0)
        return run_x64_crossover(rootfs, cmdc, cmdv, envc, envs, workdir, vol, fakeroot);

    char elfrun[PATH_MAX];
    ensure_macos_elfrun(elfrun);

    char cname[128];
    if (name) snprintf(cname, sizeof(cname), "%s", name);
    else snprintf(cname, sizeof(cname), "vmia-%d-%ld", (int)getpid(), (long)(time(NULL) % 100000));

    char home_dir[PATH_MAX];
    int temp_home = 0;
    if (vol) {
        parse_volume(vol, home_dir, NULL, NULL);
    } else if (detach) {
        snprintf(home_dir, sizeof(home_dir), "%s/%s.home", g_containers_dir, cname);
        mkdir_p(home_dir);
    } else {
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
        pid_t pid = start_instance_daemon(elfrun, layer_dir, home_dir, sock, 1, 1, fakeroot, NULL);
        FILE *f = fopen(mp, "w");
        if (!f) die("cannot write container metadata");
        fprintf(f, "name=%s\nimage=%s\nrootfs=%s\nplatform=%s\nelfrun=%s\nhome=%s\nsock=%s\nsock_dir=%s\npid=%d\nfakeroot=%d\n",
                cname, image, layer_dir, plat, elfrun, home_dir, sock, sock_dir, (int)pid, fakeroot);
        fclose(f);
        printf("%s\n", cname);
        return 0;
    }

    // Create an ephemeral APFS CoW writable container layer so `apk add`, `/etc`, etc. work freely!
    char layer_parent[PATH_MAX], layer_dir[PATH_MAX];
    snprintf(layer_parent, sizeof(layer_parent), "/private/tmp/vmia-layer.XXXXXX");
    if (!mkdtemp(layer_parent)) die("mkdtemp layer failed");
    snprintf(layer_dir, sizeof(layer_dir), "%s/root", layer_parent);
    clone_container_rootfs(rootfs, layer_dir);

    int is_tty = interactive || tty || (cmdc == 0 && isatty(STDIN_FILENO));
    char *guest_argv[MAX_ARGS];
    char script_buf[16384];
    char prog_buf[PATH_MAX];
    build_guest_argv(layer_dir, cmdc, cmdv, workdir, envc, envs, is_tty, display_mode, guest_argv, script_buf, prog_buf);

    char wl_sock[PATH_MAX] = "";
    CocoaDisplay *cocoa = NULL;
    WaylandCompositor *wl_comp = NULL;
    pthread_t wl_tid;
    int wl_started = 0;
    if (display_mode == DISPLAY_GUI) {
        snprintf(wl_sock, sizeof(wl_sock), "%s/wl-0.sock", sock_dir);
        cocoa = cocoa_display_create();
        if (!cocoa) die("failed to initialize macOS Cocoa display");
        HostDisplayHal hal = cocoa_display_hal(cocoa);
        wl_comp = wayland_compositor_create(wl_sock, &hal);
        if (!wl_comp) die("failed to start host Wayland compositor at %s", wl_sock);
        HostDisplayCallbacks cb;
        wayland_compositor_callbacks(wl_comp, &cb);
        cocoa_display_set_callbacks(cocoa, &cb);
        if (pthread_create(&wl_tid, NULL, wayland_thread_fn, wl_comp) != 0)
            die("failed to spawn Wayland compositor thread");
        wl_started = 1;
    }

    pid_t srv = start_instance_daemon(elfrun, layer_dir, home_dir, sock, 0, 1, fakeroot,
                                      display_mode == DISPLAY_GUI ? wl_sock : NULL);
    char *run_argv[MAX_ARGS + 4];
    run_argv[0] = elfrun;
    run_argv[1] = "run";
    run_argv[2] = "--instance";
    run_argv[3] = sock;
    int k = 4;
    for (int j = 0; guest_argv[j] && k < MAX_ARGS + 3; ++j) run_argv[k++] = guest_argv[j];
    run_argv[k] = NULL;

    int rc;
    if (display_mode == DISPLAY_GUI) {
        GuiRunnerArgs g = {
            .run_argv = run_argv,
            .use_pty = (is_tty && isatty(STDIN_FILENO)),
            .disp = cocoa,
            .rc = 0,
        };
        pthread_t runner_tid;
        if (pthread_create(&runner_tid, NULL, gui_runner_thread_fn, &g) != 0)
            die("failed to spawn guest runner thread");
        cocoa_display_run(cocoa);
        pthread_join(runner_tid, NULL);
        rc = g.rc;
    } else {
        rc = (is_tty && isatty(STDIN_FILENO)) ? run_wait_pty(run_argv) : run_wait(run_argv, 0);
    }

    char *stop_argv[] = {elfrun, "instance-stop", sock, NULL};
    run_wait(stop_argv, 1);
    int st;
    waitpid(srv, &st, 0);
    if (wl_started) {
        wayland_compositor_stop(wl_comp);
        pthread_join(wl_tid, NULL);
    }
    if (wl_comp) wayland_compositor_destroy(wl_comp);
    if (cocoa) cocoa_display_destroy(cocoa);
    removefile(sock_dir, NULL, REMOVEFILE_RECURSIVE);
    removefile(layer_parent, NULL, REMOVEFILE_RECURSIVE);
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
    return ((interactive || tty) && isatty(STDIN_FILENO)) ? run_wait_pty(run_argv) : run_wait(run_argv, 0);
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

static void extract_tar(const char *tar_path, const char *dest) {
    mkdir_p(dest);
    // macOS bsdtar extracts cleanly while skipping device nodes with --exclude dev/*
    char *targv[] = {"/usr/bin/tar", "-xf", (char *)tar_path, "-C", (char *)dest, "--exclude", "dev/*", NULL};
    if (run_wait(targv, 0) != 0) die("tar extraction failed for %s", tar_path);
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

    int is_x64 = (strcmp(platform, "linux/amd64") == 0);
    const char *url = is_x64 ? ALPINE_X64_URL : ALPINE_ARM64_URL;
    char local[PATH_MAX];
    snprintf(local, sizeof(local), "%s/work/mac-linux-smoke/%s", g_repo_root,
             is_x64 ? "alpine-minirootfs-3.21.3-x86_64.tar.gz" : "alpine-minirootfs-3.21.3-aarch64.tar.gz");

    char tar_src[PATH_MAX];
    if (path_is_file(local)) {
        fprintf(stderr, "[vmia] Using cached Alpine tarball %s...\n", local);
        snprintf(tar_src, sizeof(tar_src), "%s", local);
    } else {
        snprintf(tar_src, sizeof(tar_src), "%s/%s", g_state_dir,
                 is_x64 ? "alpine-minirootfs-3.21.3-x86_64.tar.gz" : "alpine-minirootfs-3.21.3-aarch64.tar.gz");
        fprintf(stderr, "[vmia] Downloading %s...\n", url);
        char *cargv[] = {"/usr/bin/curl", "-fsSL", "-o", tar_src, (char *)url, NULL};
        if (run_wait(cargv, 0) != 0) die("curl download failed");
    }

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

static void usage(void) {
    fprintf(stderr,
            "vmia: Docker-style CLI for VMIA Linux ELF containers (zero Python, Alpine rootfs + bash)\n\n"
            "Usage:\n"
            "  vmia images\n"
            "  vmia run [-it] [--rm] [-d] [--fakeroot] [--gui|--xvfb] [--name NAME] [-v HOST:GUEST[:ro|rw]] [-w DIR] [-e K=V] [--platform linux/arm64|linux/amd64] IMAGE [CMD...]\n"
            "  vmia exec [-it] [-w DIR] [-e K=V] CONTAINER CMD [ARG...]\n"
            "  vmia screenshot CONTAINER|XWD_FILE [OUT.png]\n"
            "  vmia commit CONTAINER NEW_IMAGE\n"
            "  vmia ps [-a]\n"
            "  vmia stop CONTAINER [CONTAINER...]\n"
            "  vmia rm [-f] CONTAINER [CONTAINER...]\n"
            "  vmia pull [--platform linux/arm64|linux/amd64] [NAME]\n"
            "  vmia import [--platform linux/arm64|linux/amd64] SOURCE NAME\n");
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage();
        return argc < 2 ? 2 : 0;
    }
    init_paths();
    const char *sub = argv[1];
    if (strcmp(sub, "run") == 0) return cmd_run(argc - 2, argv + 2);
    if (strcmp(sub, "exec") == 0) return cmd_exec(argc - 2, argv + 2);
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
