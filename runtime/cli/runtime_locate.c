#define _DARWIN_C_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <removefile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cli.h"

#ifdef VMIA_EMBED_RUNTIME
#include "embedded_runtime.h"
#endif

char g_repo_root[PATH_MAX];
char g_state_dir[PATH_MAX];
char g_images_dir[PATH_MAX];
char g_runtimes_dir[PATH_MAX];
char g_containers_dir[PATH_MAX];

void init_paths(void) {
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

#ifndef VMIA_EMBED_RUNTIME
static int file_newer_than(const char *a, const char *b) {
    struct stat sa, sb;
    if (stat(a, &sa) != 0) return 0;
    if (stat(b, &sb) != 0) return 1;
    return sa.st_mtime > sb.st_mtime;
}

// Whether a file the targets of runtime/sources.txt build (a "target NAME: SECTION..." line names
// a target's sections, a "[SECTION]" line starts one, its other lines are paths under runtime/), or
// the manifest itself, is newer than `out`. A manifest that cannot be read counts as newer: build.
static int targets_newer_than(const char *const targets[], size_t count, const char *out) {
    char manifest[PATH_MAX];
    snprintf(manifest, sizeof(manifest), "%s/runtime/sources.txt", g_repo_root);
    FILE *f = fopen(manifest, "r");
    if (!f) return 1;
    char sections[2048] = " ", line[1024], section[256] = "";
    int newer = file_newer_than(manifest, out);
    // First the targets' sections, then the paths of those sections.
    for (int pass = 0; pass < 2 && !newer; ++pass) {
        rewind(f);
        while (!newer && fgets(line, sizeof(line), f)) {
            char word[256], name[256];
            if (sscanf(line, "%255s", word) != 1 || word[0] == '#') continue;
            if (pass == 0) {
                if (sscanf(line, " target %255[^: \t]", name) != 1) continue;
                for (size_t i = 0; i < count; ++i) {
                    if (strcmp(name, targets[i]) != 0) continue;
                    const char *rest = strchr(line, ':');
                    for (int n = 0; rest && sscanf(rest + 1, "%255s%n", word, &n) == 1; rest += n) {
                        size_t used = strlen(sections);
                        snprintf(sections + used, sizeof(sections) - used, "%s ", word);
                    }
                }
            } else if (word[0] == '[') {
                snprintf(section, sizeof(section), " %.*s ", (int)strcspn(word + 1, "]"), word + 1);
            } else if (section[0] && strcmp(word, "include") != 0 && strcmp(word, "target") != 0 &&
                       strstr(sections, section)) {
                char source[PATH_MAX];
                snprintf(source, sizeof(source), "%s/runtime/%s", g_repo_root, word);
                newer = file_newer_than(source, out);
            }
        }
    }
    fclose(f);
    return newer;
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

void ensure_macos_elfrun(char out[PATH_MAX]) {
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
    // Out of date when build.sh, or a source of the programs it builds, changed since.
    static const char *const targets[] = {"darwin-worker", "darwin-launcher"};
    int needs_build = !path_is_file(out) || access(out, X_OK) != 0 || file_newer_than(build_sh, out) ||
                      targets_newer_than(targets, sizeof(targets) / sizeof(targets[0]), out);
    if (!needs_build) return;

    fprintf(stderr, "[vmia] Building universal zero-Python ARM64 runtime...\n");
    setenv("ELFRUN_BUILD_NETWORK", "1", 1);
    char *argv[] = {"sh", build_sh, dir, NULL};
    if (run_wait(argv, 0) != 0 || !path_is_file(out))
        die("failed to build macOS elfrun runtime via %s", build_sh);
#endif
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

int run_x64_crossover(const char *rootfs, int cmdc, char **cmdv, int envc, char **envv,
                             const char *workdir, const char *vol) {
    const char *wine = "/Applications/CrossOver.app/Contents/SharedSupport/CrossOver/bin/wine";
    char bottle_dir[PATH_MAX], bottle_check[PATH_MAX];
    snprintf(bottle_dir, sizeof(bottle_dir), "%s/work/windows-runtime-bottles", g_repo_root);
    snprintf(bottle_check, sizeof(bottle_check), "%s/elfrun-x64", bottle_dir);
    if (!path_is_file(wine) || !path_is_dir(bottle_check))
        die("CrossOver bottle 'elfrun-x64' not found for --platform linux/amd64");

    char out_dir[PATH_MAX], exe[PATH_MAX];
    snprintf(out_dir, sizeof(out_dir), "%s/win-x64", g_runtimes_dir);
    snprintf(exe, sizeof(exe), "%s/elfrun-engine-test.exe", out_dir);
    if (!path_is_file(exe)) {
        char zig[PATH_MAX], build_sh[PATH_MAX];
        snprintf(zig, sizeof(zig), "%s/work/windows-runtime-tools/zig-aarch64-macos-0.15.2/zig", g_repo_root);
        if (!path_is_file(zig)) snprintf(zig, sizeof(zig), "zig");
        snprintf(build_sh, sizeof(build_sh), "%s/runtime/windows/build_x86_64.sh", g_repo_root);
        fprintf(stderr, "[vmia] Building the x86-64 Windows worker...\n");
        char *bargv[] = {"sh", build_sh, out_dir, "--zig", zig, "--engine-test", NULL};
        if (run_wait(bargv, 0) != 0) die("failed to build the x86-64 Windows worker");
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
    if (workdir)
        fprintf(stderr, "[vmia] note: --workdir '%s' is advisory in x86-64 single-process mode\n", workdir);

    char *wargv[] = {(char *)wine, "--bottle", "elfrun-x64", "--no-quotes", exe, cmdline, NULL};
    return run_wait(wargv, 0);
}
