// The mount table and path resolution (core/fd/files.c), against fake file systems whose directory
// nodes are their paths.

#include "check.h"
#include "linux_errno.h"
#include "core/fd/files.h"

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

// An open directory of `fs` at `path`, as a descriptor.
static int open_dir(GuestFdTable *table, FakeFs *fs, const char *path) {
    FakeDir *dir = calloc(1, sizeof(*dir));
    dir->fs = fs;
    strcpy(dir->path, path);
    return guest_fd_add(table, (GuestFdResource){.metadata = dir, .kind = GUEST_FILE_KERNEL, .ops = &fake_file_ops}, 0);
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

int main(void) {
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
    int home = open_dir(&table, &root, "/home");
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
    int usr = open_dir(&table, &root, "/usr");
    root.released = 0;
    CHECK(resolves(&files, usr, "lib/x.so", 0, "root", "/usr", "lib/x.so", 0));
    CHECK(resolves(&files, usr, "../proc/self", 0, "proc", "/", "self", 0));
    CHECK_EQ(root.released, 2);
    int shm_dir = open_dir(&table, &shm, "/sub");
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
    int child_dir = open_dir(&child_table, &root, "/usr");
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
