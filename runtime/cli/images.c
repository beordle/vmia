#define _DARWIN_C_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <fts.h>
#include <limits.h>
#include <removefile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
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
// windows/build.py pack_rootfs makes it: directories, regular files and symbolic links keep their
// modes, links stay links wherever they point, and hard links share one copy of their data. A file
// is root's unless the guest gave it an owner (its user.vmia.owner attribute, core/owner.h).
typedef struct {
    char *guest_name;
    char *host_path; // a regular file's, else NULL
    char *target;    // a symbolic link's, else NULL
    uint32_t mode;
    uint32_t uid, gid;
    uint64_t size;   // of the data: the file's contents or the link's target
    dev_t dev;
    ino_t ino;
    int linked;      // a regular file with more than one name
    int duplicate;   // shares the data of an earlier entry
    uint64_t path_off;
    uint64_t data_off;
} PackEntry;

static uint32_t le32_at(const unsigned char *bytes) {
    return (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

// The owner the guest recorded for a host file (core/owner.h: version 1, flags, uid at 4, gid at
// 8, mode bits at 12), over the mode's permission bits; root's when there is none.
static void pack_owner(const char *path, PackEntry *entry) {
    unsigned char record[16];
    if (getxattr(path, "user.vmia.owner", record, sizeof(record), 0, XATTR_NOFOLLOW) != (ssize_t)sizeof(record) ||
        record[0] != 1)
        return;
    entry->uid = le32_at(record + 4);
    entry->gid = le32_at(record + 8);
    uint32_t bits = le32_at(record + 12);
    entry->mode = record[1] & 1 ? (entry->mode & ~07777u) | (bits & 07777u) : entry->mode | (bits & 07000u);
}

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
    pack_owner(ent->fts_path, &entry);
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
    uint64_t path_cursor = 24 + 40 * (uint64_t)count;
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

    fwrite("ELFROOT3", 1, 8, out);
    uint64_t hdr[2] = {(uint64_t)count, pool_end};
    fwrite(hdr, sizeof(uint64_t), 2, out);
    for (size_t i = 0; i < count; ++i) {
        uint64_t rec[3] = {entries[i].path_off, entries[i].data_off, entries[i].size};
        uint32_t mode[4] = {entries[i].mode, 0, entries[i].uid, entries[i].gid};
        fwrite(rec, sizeof(uint64_t), 3, out);
        fwrite(mode, sizeof(uint32_t), 4, out);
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

int pack_rootfs_c(const char *root_dir, const char *archive_path) {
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
