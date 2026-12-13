#include "environment.h"

#include <stdio.h>
#include <string.h>

static int join(char *out, const char *state_dir, const char *leaf) {
    int size = snprintf(out, ENVIRONMENT_PATH_MAX, "%s/%s", state_dir, leaf);
    return size > 0 && size < ENVIRONMENT_PATH_MAX ? 0 : -1;
}

int default_environment_paths(const char *state_dir, DefaultEnvironment *environment) {
    return join(environment->image, state_dir, "images/default") ||
                   join(environment->root, state_dir, "images/default/rootfs") ||
                   join(environment->home, state_dir, "home") || join(environment->layer, state_dir, "packages") ||
                   join(environment->downloads, state_dir, "cache/downloads")
               ? -1
               : 0;
}

// Alpine 3.21.3, the release tests/ and AGENTS.md use. The digests are those Alpine publishes
// next to each archive (ARCHIVE.sha256).
static const struct {
    const char *platform;
    DefaultArchive archive;
} archives[] = {
    {"linux/amd64",
     {"alpine-minirootfs-3.21.3-x86_64.tar.gz",
      "https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz",
      "1a694899e406ce55d32334c47ac0b2efb6c06d7e878102d1840892ad44cd5239"}},
    {"linux/arm64",
     {"alpine-minirootfs-3.21.3-aarch64.tar.gz",
      "https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/aarch64/alpine-minirootfs-3.21.3-aarch64.tar.gz",
      "ead8a4b37867bd19e7417dd078748e2312c0aea364403d96758d63ea8ff261ea"}},
};

const DefaultArchive *default_environment_archive(const char *platform) {
    for (size_t i = 0; i < sizeof(archives) / sizeof(*archives); ++i)
        if (platform && !strcmp(platform, archives[i].platform)) return &archives[i].archive;
    return NULL;
}

int default_environment_spec(RunSpec *spec, const DefaultEnvironment *environment, const RunHost *host,
                             bool input_terminal) {
    spec->root_kind = RUN_ROOT_DIRECTORY;
    spec->root = (RunMount){.host = environment->root, .guest = "/", .read_only = true};
    spec->image = NULL;
    spec->upper = environment->layer;
    // A -v of the user's at /root takes home's place.
    int home = 1;
    for (size_t i = 0; i < spec->mount_count; ++i)
        if (!strcmp(spec->mounts[i].guest, "/root") || !strcmp(spec->mounts[i].guest, "/root/")) home = 0;
    if (home) {
        RunMount mount = {.host = environment->home, .guest = "/root"};
        if (host->cache_policy) mount.cache = RUN_CACHE_REVALIDATE;
        if (run_spec_add_mount(spec, &mount)) return -1;
    }
    if (!spec->cwd) spec->cwd = "/root";
    if (!spec->argv.count) {
        // Alpine's /etc/profile, and the guest reads the caller's terminal, when it has one (-t
        // asks for one all the same).
        if (run_strings_add(&spec->argv, "/bin/sh") || run_strings_add(&spec->argv, "-l")) return -1;
        spec->interactive = true;
        spec->tty = spec->tty || (input_terminal && !spec->detach);
    }
    return 0;
}
