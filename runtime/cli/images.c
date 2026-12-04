#define _DARWIN_C_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <limits.h>
#include <removefile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cli.h"

static const char *ALPINE_ARM64_URL =
    "https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/aarch64/alpine-minirootfs-3.21.3-aarch64.tar.gz";
static const char *ALPINE_X64_URL =
    "https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz";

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

int resolve_image(const char *spec, const char *req_platform, char rootfs_out[PATH_MAX], char plat_out[32]) {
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

// The guest's libraries and configuration as an ELFROOT3 image (core/fs/imagefs.h), as
// tools/pack_rootfs.py makes it: directories, regular files and symbolic links keep their
// modes, links stay links wherever they point, and hard links share one copy of their data. A file
// is root's unless the guest gave it an owner (its user.vmia.owner attribute, core/fd/owner.h).
int cmd_images(void) {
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

int cmd_import(int argc, char **argv) {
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

int cmd_pull(int argc, char **argv) {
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

int cmd_commit(int argc, char **argv) {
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
