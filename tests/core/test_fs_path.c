// The mount table and path resolution (core/fd/files.c), against fake file systems whose directory
// nodes are their paths.

#include "check.h"
#include "linux_errno.h"
#include "core/fd/files.h"
#include "core/fd/sys_file.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *name;
    int released;
} FakeFs;

typedef struct {
    FakeFs *fs;
    char path[64];
} FakeDir;

static const KernelFileOps fake_file_ops;

static int fake_describe(void *fs, KernelFsNode node, char *out, size_t cap) {
    (void)fs;
    const char *path = node.handle ? ((FakeDir *)node.handle)->path : "/";
    if (strlen(path) >= cap) return -LINUX_ENAMETOOLONG;
    strcpy(out, path);
    return 0;
}

static int fake_node_of(void *fs, const GuestFdResource *file, KernelFsNode *out) {
    if (file->ops != &fake_file_ops || ((FakeDir *)file->metadata)->fs != fs) return -LINUX_ENOTDIR;
    FakeDir *copy = malloc(sizeof(*copy));
    *copy = *(FakeDir *)file->metadata;
    *out = (KernelFsNode){(uintptr_t)copy, 0};
    return 0;
}

static void fake_node_release(void *fs, KernelFsNode node) {
    ++((FakeFs *)fs)->released;
    free((void *)node.handle);
}

static const KernelFsOps fake_ops = {
    .describe = fake_describe, .node_of = fake_node_of, .node_release = fake_node_release,
};

static void close_fake(void *object) { free(object); }
static const KernelFileOps fake_file_ops = {.close = close_fake};

// An open directory of `fs` at `path`, as a descriptor, opened through the mount of `fs` in
// `files`, as the kernel's open records it (GuestFdResource.mount_id, kernel_path_stamp).
static int open_dir(const KernelFiles *files, GuestFdTable *table, FakeFs *fs, const char *path) {
    FakeDir *dir = calloc(1, sizeof(*dir));
    dir->fs = fs;
    strcpy(dir->path, path);
    uint32_t mount_id = 0;
    for (unsigned i = 0; i < files->fs->mount_count; ++i)
        if (files->fs->mounts[i].fs == fs) mount_id = files->fs->mounts[i].mountinfo_id;
    return guest_fd_add(table,
                        (GuestFdResource){.metadata = dir, .kind = GUEST_FILE_KERNEL, .ops = &fake_file_ops,
                                          .mount_id = mount_id},
                        0);
}

static const char *node_path(KernelFsNode node) {
    return node.handle ? ((FakeDir *)node.handle)->path : "/";
}

// Resolves and checks which file system, directory and rest it lands on.
static int resolves(KernelFiles *files, int dirfd, const char *path, unsigned flags,
                    const char *fs_name, const char *dir, const char *rest, int trailing) {
    KernelPath out;
    int error = kernel_path_resolve(files, dirfd, path, flags, &out);
    int ok = !error && !strcmp(((FakeFs *)out.mount->fs)->name, fs_name) &&
             !strcmp(node_path(out.node), dir) && !strcmp(out.rest, rest) && out.trailing_slash == trailing;
    if (!ok)
        fprintf(stderr, "resolve(%d, \"%s\") = %d %s:%s rest \"%s\" trailing %d; expected %s:%s \"%s\" %d\n",
                dirfd, path, error, error ? "-" : ((FakeFs *)out.mount->fs)->name,
                error ? "-" : node_path(out.node), error ? "-" : out.rest, error ? 0 : out.trailing_slash,
                fs_name, dir, rest, trailing);
    if (!error) kernel_path_release(&out);
    return ok;
}

static int fails(KernelFiles *files, int dirfd, const char *path, unsigned flags, int expected) {
    KernelPath out;
    int error = kernel_path_resolve(files, dirfd, path, flags, &out);
    if (!error) kernel_path_release(&out);
    if (error != expected) fprintf(stderr, "resolve(%d, \"%s\") = %d, expected %d\n", dirfd, path, error, expected);
    return error == expected;
}

// Count calls rather than time. A final regular file needs one fresh
// status per walk, even when the caller also wants its resolved name.
static int counted_stat(void *fs, KernelFsNode dir, const char *name, int nofollow, KernelStat *out) {
    (void)dir;
    (void)nofollow;
    unsigned *calls = fs;
    if (!strcmp(name, "gone")) ++*calls;
    if (strcmp(name, "leaf")) return -LINUX_ENOENT;
    *out = (KernelStat){.mode = KERNEL_S_IFREG | 0644, .ino = ++*calls};
    return 0;
}

static int counted_lookup(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    (void)child;
    return counted_stat(fs, dir, name, 1, out);
}

static void test_leaf_stat(KernelFiles *files) {
    static const KernelFsOps ops = {.stat = counted_stat, .lookup = counted_lookup};
    static unsigned calls;
    KernelMount *measure = kernel_files_mount(files, "/measure", &ops, &calls, (KernelFsNode){0}, 0);
    CHECK(measure);
    for (unsigned i = 1; i <= 2; ++i) {
        char name[KERNEL_PATH_MAX] = "/measure/leaf", resolved[64] = {0};
        KernelStat status = {0};
        const KernelMount *owner = NULL;
        CHECK_EQ(kernel_files_stat_named(files, KERNEL_AT_FDCWD, name, 0, &status, &owner, resolved, sizeof(resolved)), 0);
        CHECK(owner == measure);
        CHECK(!strcmp(resolved, "/measure/leaf"));
        CHECK_EQ(status.ino, i);
        CHECK_EQ(calls, i);
    }
}

static int counted_tree(void *fs, const char *path, unsigned flags, KernelStat *out, char *redirect) {
    (void)redirect;
    unsigned *calls = fs;
    ++*calls;
    if (!strcmp(path, "root-link") && flags == KERNEL_TREE_NOFOLLOW) {
        *out = (KernelStat){.mode = KERNEL_S_IFLNK | 0777, .ino = *calls};
        return 0;
    }
    if (!strcmp(path, "root-file")) {
        *out = (KernelStat){.mode = KERNEL_S_IFREG | 0644, .ino = *calls};
        return 0;
    }
    if (!strcmp(path, "gone/missing") || !strcmp(path, "missing")) return -LINUX_ENOENT;
    if (strcmp(path, "a/b/leaf")) return KERNEL_FS_WALK;
    *out = (KernelStat){.mode = KERNEL_S_IFREG | 0644, .ino = *calls};
    return 0;
}

static int counted_open_tree(void *fs, const char *path, uint64_t flags, KernelOpened *out, char *redirect) {
    (void)redirect;
    (void)flags;
    (void)out;
    unsigned *calls = fs;
    ++*calls;
    return !strcmp(path, "a/b/denied") ? -LINUX_EACCES : KERNEL_FS_WALK;
}

// A prefix probe validates only the directories before the mount.
// An optional combined call stats the suffix on the mounted fs itself.
typedef struct {
    unsigned probes, lookups;
    int refuse;
} PrefixFs;

static int prefix_tree(void *fs, const char *path, unsigned flags, KernelStat *out, char *redirect) {
    PrefixFs *prefix = fs;
    ++prefix->probes;
    CHECK(!strcmp(path, "a/b"));
    CHECK(!flags && !redirect);
    if (prefix->refuse) return KERNEL_FS_WALK;
    *out = (KernelStat){.mode = KERNEL_S_IFDIR | 0755};
    return 0;
}

static int prefix_lookup(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    (void)dir;
    (void)child;
    PrefixFs *prefix = fs;
    ++prefix->lookups;
    CHECK(!strcmp(name, "a") || (!prefix->refuse && !strcmp(name, "b")));
    *out = (KernelStat){.mode = prefix->refuse ? (KERNEL_S_IFREG | 0644) : (KERNEL_S_IFDIR | 0755)};
    return 0;
}

static int prefix_stat(void *fs, KernelFsNode dir, const char *name, int nofollow, KernelStat *out) {
    (void)nofollow;
    return prefix_lookup(fs, dir, name, out, NULL);
}

static int mounted_stat(void *fs, KernelFsNode dir, const char *path, int nofollow,
                        KernelStat *out, KernelFsLink *link) {
    (void)link;
    return counted_stat(fs, dir, path, nofollow, out);
}

static int mounted_open(void *fs, KernelFsNode dir, const char *path, uint64_t flags,
                        KernelOpened *out, KernelFsLink *link) {
    (void)dir;
    (void)link;
    return counted_open_tree(fs, path, flags, out, NULL);
}

static int combined_stat(void *fs, const char *parent, const KernelMount *mounted,
                         const char *suffix, KernelStat *out) {
    PrefixFs *prefix = fs;
    CHECK(!strcmp(parent, "a/b"));
    CHECK(!strcmp(mounted->prefix, "/a/b/mnt"));
    CHECK(!strcmp(suffix, "leaf"));
    ++prefix->probes;
    if (prefix->refuse) return KERNEL_FS_WALK;
    unsigned *calls = mounted->fs;
    if (++*calls == 2) return -LINUX_ENOENT;
    *out = (KernelStat){.mode = KERNEL_S_IFREG | 0644, .ino = *calls};
    return 0;
}

static void test_combined_stat(void) {
    GuestFdTable table;
    guest_fd_table_init(&table);
    KernelFiles files;
    CHECK_EQ(kernel_files_init(&files, &table, GUEST_X86_64, NULL), 0);
    const KernelFsOps ops = {.stat = prefix_stat, .lookup = prefix_lookup};
    const KernelFsOps mounted_ops = {.stat = counted_stat, .stat_whole = mounted_stat, .open_whole = mounted_open};
    PrefixFs prefix = {0};
    unsigned calls = 0;
    KernelMount *mounted = kernel_files_mount(&files, "/a/b/mnt", &mounted_ops, &calls, (KernelFsNode){0}, 0);
    KernelMount *root = kernel_files_mount(&files, "/", &ops, &prefix, (KernelFsNode){0}, 0);
    CHECK(root && mounted);
    if (root && mounted) {
        root->stat_tree = prefix_tree;
        root->stat_crossing = combined_stat;
        char name[KERNEL_PATH_MAX] = "/a/b/mnt/leaf";
        KernelStat st;
        const KernelMount *owner;
        for (unsigned i = 1; i <= 3; ++i) {
            int rc = kernel_files_stat_named(&files, KERNEL_AT_FDCWD, name, 0, &st, &owner, NULL, 0);
            CHECK_EQ(rc, i == 2 ? -LINUX_ENOENT : 0);
            if (!rc) {
                CHECK(owner == mounted);
                CHECK_EQ(st.ino, i);
            }
            CHECK_EQ(calls, i);
            CHECK_EQ(prefix.probes, i);
        }
        CHECK_EQ(prefix.lookups, 0);
        // A changed parent now forces a component walk, not the old answer.
        prefix.refuse = 1;
        CHECK_EQ(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, name, 0, &st, NULL, NULL, 0), -LINUX_ENOTDIR);
        CHECK_EQ(prefix.lookups, 1);
        CHECK_EQ(calls, 3);
        // A newly attached mount must take precedence over the former suffix.
        prefix.refuse = 0;
        unsigned child_calls = 0;
        KernelMount *child = kernel_files_mount(&files, "/a/b/mnt/child", &mounted_ops,
                                                 &child_calls, (KernelFsNode){0}, 0);
        CHECK(child);
        strcpy(name, "/a/b/mnt/child/leaf");
        CHECK_EQ(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, name, 0, &st, &owner, NULL, 0), 0);
        CHECK(owner == child);
        CHECK_EQ(child_calls, 1);
        CHECK_EQ(calls, 3);
    }
    kernel_files_release(&files);
}

static void test_mount_prefix(void) {
    GuestFdTable table;
    guest_fd_table_init(&table);
    KernelFiles files;
    CHECK_EQ(kernel_files_init(&files, &table, GUEST_X86_64, NULL), 0);
    const KernelFsOps ops = {.stat = prefix_stat, .lookup = prefix_lookup};
    PrefixFs prefix = {0};
    KernelMount *mounted = kernel_files_mount(&files, "/a/b/mnt", &fake_ops, NULL, (KernelFsNode){0}, 0);
    KernelMount *root = kernel_files_mount(&files, "/", &ops, &prefix, (KernelFsNode){0}, 0);
    CHECK(root && mounted);
    if (root && mounted) {
        root->stat_tree = prefix_tree;
        KernelStat st;
        KernelPath path;
        const char *paths[] = {"/a//b/mnt/leaf", "/a/b//mnt/"};
        for (unsigned i = 0; i < 2; ++i) {
            int error = kernel_path_resolve_stat(&files, KERNEL_AT_FDCWD, paths[i], KERNEL_PATH_FOLLOW, &path, &st);
            CHECK_EQ(error, 0);
            if (!error) {
                CHECK(path.mount == mounted);
                CHECK(!strcmp(path.rest, i ? "" : "leaf"));
                CHECK_EQ(path.trailing_slash, (int)i);
                kernel_path_release(&path);
            }
        }
        CHECK_EQ(prefix.probes, 2);
        CHECK_EQ(prefix.lookups, 0);
        // Re-probe on each call. On a link or ambiguous result, restart
        // from the original component, even when it is now a regular file.
        prefix.refuse = 1;
        CHECK_EQ(kernel_path_resolve_stat(&files, KERNEL_AT_FDCWD, paths[0], KERNEL_PATH_FOLLOW, &path, &st),
                 -LINUX_ENOTDIR);
        CHECK_EQ(prefix.probes, 3);
        CHECK_EQ(prefix.lookups, 1);
        KernelMount fallback = {.prefix = "/a"};
        root->fallback = &fallback;
        CHECK_EQ(kernel_path_resolve_stat(&files, KERNEL_AT_FDCWD, paths[0], KERNEL_PATH_FOLLOW, &path, &st),
                 -LINUX_ENOTDIR);
        CHECK_EQ(prefix.probes, 3);
        CHECK_EQ(prefix.lookups, 2);
    }
    kernel_files_release(&files);
}

// A mounted suffix still belongs to the guest walker. The server can
// supply a root link's raw target without walking that suffix itself.
typedef struct {
    FakeFs base;
    const char *target;
    unsigned probes, reads;
} LinkFs;

static int link_lookup(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    (void)fs;
    (void)dir;
    (void)child;
    if (strcmp(name, "alias")) return -LINUX_ENOENT;
    *out = (KernelStat){.mode = KERNEL_S_IFLNK | 0777};
    return 0;
}

static int link_stat(void *fs, KernelFsNode dir, const char *name, int nofollow, KernelStat *out) {
    (void)nofollow;
    return link_lookup(fs, dir, name, out, NULL);
}

static int link_probe(void *fs, const char *path, unsigned flags, KernelStat *out, char *redirect) {
    (void)out;
    LinkFs *link = fs;
    ++link->probes;
    CHECK(!strcmp(path, "alias"));
    CHECK_EQ(flags, KERNEL_TREE_READLINK);
    if (!link->target) return KERNEL_FS_WALK;
    strcpy(redirect, link->target);
    return KERNEL_FS_RAW_LINK;
}

static int64_t link_read(void *fs, KernelFsNode node, const char *path, char *out, size_t cap) {
    (void)node;
    LinkFs *link = fs;
    ++link->reads;
    CHECK(!strcmp(path, "alias"));
    const char *target = link->target ? link->target : "one";
    if (strlen(target) > cap) return -LINUX_ENAMETOOLONG;
    memcpy(out, target, strlen(target));
    return (int64_t)strlen(target);
}

static void test_root_link(void) {
    GuestFdTable table;
    guest_fd_table_init(&table);
    KernelFiles files;
    CHECK_EQ(kernel_files_init(&files, &table, GUEST_X86_64, NULL), 0);
    const KernelFsOps ops = {.stat = link_stat, .lookup = link_lookup, .readlink = link_read};
    LinkFs link = {.base = {.name = "root"}, .target = "one"};
    FakeFs one = {.name = "one"}, two = {.name = "two"};
    CHECK(kernel_files_mount(&files, "/one", &fake_ops, &one, (KernelFsNode){0}, 0));
    CHECK(kernel_files_mount(&files, "/two", &fake_ops, &two, (KernelFsNode){0}, 0));
    KernelMount *root = kernel_files_mount(&files, "/", &ops, &link, (KernelFsNode){0}, 0);
    CHECK(root);
    if (root) {
        root->stat_tree = link_probe;
        CHECK(resolves(&files, KERNEL_AT_FDCWD, "/alias/leaf", 0, "one", "/", "leaf", 0));
        link.target = "/two";
        CHECK(resolves(&files, KERNEL_AT_FDCWD, "/alias/leaf/", 0, "two", "/", "leaf", 1));
        CHECK_EQ(link.probes, 2);
        CHECK_EQ(link.reads, 0);
        link.target = NULL;
        CHECK(resolves(&files, KERNEL_AT_FDCWD, "/alias/leaf", 0, "one", "/", "leaf", 0));
        CHECK_EQ(link.probes, 3);
        CHECK_EQ(link.reads, 1);
        CHECK(fails(&files, KERNEL_AT_FDCWD, "/alias/leaf", KERNEL_PATH_NO_SYMLINKS, -LINUX_ELOOP));
        CHECK_EQ(link.probes, 3);
        link.target = "alias";
        CHECK(fails(&files, KERNEL_AT_FDCWD, "/alias/leaf", 0, -LINUX_ELOOP));
        CHECK_EQ(link.probes, 3 + KERNEL_LINKS_MAX + 1);
        CHECK_EQ(link.reads, 1);
    }
    kernel_files_release(&files);
}

static void test_tree_queries(void) {
    GuestFdTable table;
    guest_fd_table_init(&table);
    KernelFiles files;
    CHECK_EQ(kernel_files_init(&files, &table, GUEST_X86_64, NULL), 0);
    const KernelFsOps ops = {.stat = counted_stat, .lookup = counted_lookup};
    unsigned calls = 0;
    CHECK(kernel_files_mount(&files, "/a/mounted", &fake_ops, NULL, (KernelFsNode){0}, 0));
    KernelMount *root = kernel_files_mount(&files, "/", &ops, &calls, (KernelFsNode){0}, 0);
    CHECK(root);
    if (root) {
        root->stat_tree = counted_tree;
        root->open_tree = counted_open_tree;
        KernelPath dir;
        CHECK_EQ(kernel_path_resolve(&files, KERNEL_AT_FDCWD, "/a//b/dir", KERNEL_PATH_OPEN_READ, &dir), 0);
        CHECK_EQ(dir.whole, KERNEL_PATH_OPEN_READ);
        CHECK(!strcmp(dir.rest, "a/b/dir"));
        kernel_path_release(&dir);
        KernelMount fallback = {.prefix = "/etc"};
        root->fallback = &fallback;
        KernelStat st;
        char resolved[64];
        for (unsigned i = 1; i <= 2; ++i) {
            char name[KERNEL_PATH_MAX] = "/a//b/leaf";
            CHECK_EQ(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, name, 0, &st, NULL, resolved, sizeof(resolved)), 0);
            CHECK(!strcmp(resolved, "/a/b/leaf"));
            CHECK_EQ(calls, i);
            CHECK_EQ(st.ino, i);
        }
        char slash[KERNEL_PATH_MAX] = "/a/b/leaf/";
        CHECK_EQ(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, slash, 0, &st, NULL, resolved, sizeof(resolved)), -LINUX_ENOTDIR);
        CHECK_EQ(calls, 3);
        const char *paths[] = {"/a/mounted/x", "/a/b/../x", "/etc/file"};
        for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
            KernelPath path;
            int error = kernel_path_resolve_stat(&files, KERNEL_AT_FDCWD, paths[i], KERNEL_PATH_FOLLOW, &path, &st);
            if (!error) kernel_path_release(&path);
            error = kernel_path_resolve(&files, KERNEL_AT_FDCWD, paths[i], KERNEL_PATH_OPEN_READ, &path);
            if (!error) {
                CHECK(!path.whole);
                kernel_path_release(&path);
            }
            CHECK_EQ(calls, 3);
        }
        root->fallback = NULL;
        char missing[KERNEL_PATH_MAX] = "/gone/missing";
        CHECK_EQ(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, missing, 0, &st, NULL, NULL, 0), -LINUX_ENOENT);
        CHECK_EQ(calls, 4);
        // A single component under the root still needs a fresh tree probe.
        char single[KERNEL_PATH_MAX] = "/root-file";
        for (unsigned i = 5; i <= 6; ++i) {
            CHECK_EQ(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, single, 0, &st, NULL,
                                             resolved, sizeof(resolved)), 0);
            CHECK(!strcmp(resolved, single));
            CHECK_EQ(st.ino, i);
            CHECK_EQ(calls, i);
        }
        strcpy(single, "/root-file/");
        CHECK_EQ(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, single, 0, &st, NULL, NULL, 0), -LINUX_ENOTDIR);
        strcpy(single, "/root-link");
        CHECK_EQ(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, single, KERNEL_AT_SYMLINK_NOFOLLOW,
                                         &st, NULL, NULL, 0), 0);
        CHECK_EQ(st.mode, KERNEL_S_IFLNK | 0777);
        strcpy(single, "/missing");
        CHECK_EQ(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, single, 0, &st, NULL, NULL, 0), -LINUX_ENOENT);
        CHECK_EQ(calls, 9);

        // Only an inconclusive probe should retry by component. The mock
        // walker cannot find "a", so a second walk would hide a real denial.
        char request[] = "/a/b/denied";
        GuestRegion region = {.start = {(uintptr_t)request}, .size = sizeof(request), .permissions = GUEST_READ};
        GuestMemory memory = {.regions = &region, .region_count = 1, .page_size = 4096};
        uint64_t args[6] = {(uint64_t)(int64_t)KERNEL_AT_FDCWD, (uintptr_t)request, KOPEN_RDONLY};
        CHECK_EQ(kernel_files_openat(&files, &memory, args, 0), -LINUX_EACCES);
        CHECK_EQ(calls, 10);
        strcpy(request, "/a/b/retry");
        CHECK_EQ(kernel_files_openat(&files, &memory, args, 0), -LINUX_ENOENT);
        CHECK_EQ(calls, 11);
    }
    kernel_files_release(&files);
}

int main(void) {
    test_mount_prefix();
    test_combined_stat();
    test_root_link();
    test_tree_queries();
    GuestFdTable table;
    guest_fd_table_init(&table);
    KernelFiles files;
    CHECK_EQ(kernel_files_init(&files, &table, GUEST_X86_64, NULL), 0);
    FakeFs root = {.name = "root"}, proc = {.name = "proc"}, dev = {.name = "dev"}, shm = {.name = "shm"};

    // Mount order does not matter: the deepest prefix wins.
    CHECK(kernel_files_mount(&files, "/dev/shm", &fake_ops, &shm, (KernelFsNode){0}, 0));
    CHECK(kernel_files_mount(&files, "/proc", &fake_ops, &proc, (KernelFsNode){0}, 0));
    CHECK(kernel_files_mount(&files, "/", &fake_ops, &root, (KernelFsNode){0}, 0));
    CHECK(kernel_files_mount(&files, "/dev", &fake_ops, &dev, (KernelFsNode){0}, 0));
    CHECK(!kernel_files_mount(&files, "/bad/", &fake_ops, &dev, (KernelFsNode){0}, 0));
    CHECK(!kernel_files_mount(&files, "relative", &fake_ops, &dev, (KernelFsNode){0}, 0));
    CHECK(files.fs->cwd.mount && !strcmp(files.fs->cwd.mount->prefix, "/"));

    test_leaf_stat(&files);

    // Absolute paths choose the longest prefix on a component boundary.
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "/dev/shm/x", 0, "shm", "/", "x", 0));
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "/dev/null", 0, "dev", "/", "null", 0));
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "/devices/a", 0, "root", "/", "devices/a", 0));
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "/proc", 0, "proc", "/", "", 0));
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "/", 0, "root", "/", "", 1));
    // "..", ".", repeated and trailing slashes; ".." stops at the root and crosses mounts.
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "/../../etc", 0, "root", "/", "etc", 0));
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "//usr///lib/./", 0, "root", "/", "usr/lib", 1));
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "/dev/shm/../null", 0, "dev", "/", "null", 0));
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "/proc/../dev/shm", 0, "shm", "/", "", 0));

    // Relative paths from the working directory, which is the root of "/".
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "usr/bin", 0, "root", "/", "usr/bin", 0));
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "dev/shm/y", 0, "shm", "/", "y", 0));

    // A working directory inside the root file system.
    int home = open_dir(&files, &table, &root, "/home");
    KernelFsNode home_node;
    CHECK_EQ(fake_node_of(&root, guest_fd_get(&table, home), &home_node), 0);
    files.fs->cwd.node = home_node;
    files.fs->cwd.node_owned = 1;
    strcpy(files.fs->cwd.path, "/home");
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "a/b", 0, "root", "/home", "a/b", 0));
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "./a/../c/", 0, "root", "/home", "c", 1));
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "../etc", 0, "root", "/", "etc", 0));
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "../dev/zero", 0, "dev", "/", "zero", 0));
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "..", 0, "root", "/", "", 0));

    // Relative to a directory descriptor: its node is used while the path stays below it, and
    // released either way.
    int usr = open_dir(&files, &table, &root, "/usr");
    root.released = 0;
    CHECK(resolves(&files, usr, "lib/x.so", 0, "root", "/usr", "lib/x.so", 0));
    CHECK(resolves(&files, usr, "../proc/self", 0, "proc", "/", "self", 0));
    CHECK_EQ(root.released, 2);
    int shm_dir = open_dir(&files, &table, &shm, "/sub");
    CHECK(resolves(&files, shm_dir, "f", 0, "shm", "/sub", "f", 0));
    CHECK(resolves(&files, shm_dir, "../..", 0, "dev", "/", "", 0));

    // AT_EMPTY_PATH names the directory itself; without it "" does not exist.
    CHECK(resolves(&files, usr, "", KERNEL_PATH_EMPTY_OK, "root", "/usr", "", 0));
    CHECK(fails(&files, usr, "", 0, -LINUX_ENOENT));
    CHECK(fails(&files, 99, "x", 0, -LINUX_EBADF));
    // A descriptor no file system recognizes as a directory.
    int other = guest_fd_add(&table, (GuestFdResource){.kind = GUEST_FILE_KERNEL}, 0);
    CHECK(fails(&files, other, "x", 0, -LINUX_ENOTDIR));
    // Absolute paths ignore dirfd, even a bad one.
    CHECK(resolves(&files, 99, "/etc", 0, "root", "/", "etc", 0));

    char long_path[KERNEL_PATH_MAX + 8];
    memset(long_path, 'a', sizeof(long_path) - 1);
    long_path[0] = '/';
    long_path[sizeof(long_path) - 1] = 0;
    CHECK(fails(&files, KERNEL_AT_FDCWD, long_path, 0, -LINUX_ENAMETOOLONG));

    // Adding a mount moves table entries; the working directory follows its mount.
    const KernelMount *cwd_mount = files.fs->cwd.mount;
    FakeFs tmp = {.name = "tmp"};
    CHECK(kernel_files_mount(&files, "/home/tmp", &fake_ops, &tmp, (KernelFsNode){0}, 0));
    CHECK(files.fs->cwd.mount != cwd_mount && !strcmp(files.fs->cwd.mount->prefix, "/"));
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "tmp/x", 0, "tmp", "/", "x", 0));

    // Sharing filesystem state preserves the cwd after the creator exits. Directory
    // lookups through an FD still use the caller's own table.
    GuestFdTable child_table;
    guest_fd_table_init(&child_table);
    KernelFiles child;
    CHECK_EQ(kernel_files_inherit(&files, &child, &child_table, 1), 0);
    CHECK(fails(&child, usr, "x", 0, -LINUX_EBADF));
    int child_dir = open_dir(&child, &child_table, &root, "/usr");
    CHECK_EQ(kernel_files_fchdir(&child, child_dir), 0);
    CHECK(resolves(&files, KERNEL_AT_FDCWD, "x", 0, "root", "/usr", "x", 0));
    int released = root.released;
    kernel_files_release(&files);
    CHECK_EQ(root.released, released);
    CHECK(resolves(&child, KERNEL_AT_FDCWD, "x", 0, "root", "/usr", "x", 0));
    kernel_files_release(&child);
    CHECK_EQ(root.released, released + 1);
    guest_fd_close(&child_table, child_dir);
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) guest_fd_close(&table, fd);
    return check_result();
}
