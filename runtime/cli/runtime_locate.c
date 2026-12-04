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

void ensure_macos_rosetta(char out[PATH_MAX]) {
    const char *override = getenv("VMIA_ROSETTA_WORKER");
    if (override && *override) {
        if (!realpath(override, out) || access(out, X_OK))
            die("VMIA_ROSETTA_WORKER is not executable: %s", override);
        return;
    }

    snprintf(out, PATH_MAX, "%s/macos-rosetta/elfrun", g_runtimes_dir);
    char build[PATH_MAX];
    snprintf(build, sizeof(build), "%s/runtime/build_rosetta_macos.sh", g_repo_root);
    int stale = access(out, X_OK) != 0;
#ifndef VMIA_EMBED_RUNTIME
    static const char *const targets[] = {"darwin-x86_64-worker", "darwin-rosetta-launcher"};
    stale = stale || file_newer_than(build, out) ||
            targets_newer_than(targets, sizeof(targets) / sizeof(targets[0]), out);
#endif
    if (!stale) return;
    if (!path_is_file(build))
        die("set VMIA_ROSETTA_WORKER to a VMIA elfrun built with runtime/build_rosetta_macos.sh");
    char *argv[] = {"/bin/sh", build, out, NULL};
    if (run_wait(argv, 0) != 0 || access(out, X_OK))
        die("failed to build the native Rosetta runtime via %s", build);
}
