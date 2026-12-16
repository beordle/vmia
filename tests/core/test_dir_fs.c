// A host directory as a guest file system (host/posix/dir_fs.c): the guest cannot leave it, by
// "..", by symbolic links or by a directory moved out of it; and what it opens are host files.

#include "check.h"
#include "dir_fs.h"
#include "linux_errno.h"
#include "host_file.h"
#include "fs/listing.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char outside[256], root[512];

static void write_file(const char *path, const char *text) {
    FILE *file = fopen(path, "w");
    CHECK(file != NULL);
    if (!file) return;
    fputs(text, file);
    CHECK_EQ(fclose(file), 0);
}

// What the file at `path` inside the file system holds, "" when it cannot be opened.
static const char *contents(DirFs *fs, KernelFsNode dir, const char *path, int *error) {
    static char text[64];
    text[0] = 0;
    KernelOpened opened;
    *error = dir_fs_ops.open(fs, dir, path, KOPEN_RDONLY, 0, NULL, &opened);
    if (*error) return text;
    int64_t size = opened.resource.ops->read(opened.resource.metadata, text, sizeof(text) - 1, 0);
    text[size > 0 ? size : 0] = 0;
    kernel_opened_release(&opened);
    return text;
}

static void setup(void) {
    char template[] = "/tmp/dir_fs.XXXXXX";
    CHECK(mkdtemp(template) != NULL);
    snprintf(outside, sizeof(outside), "%s", template);
    snprintf(root, sizeof(root), "%s/root", outside);
    char path[600];
    CHECK(mkdir(root, 0755) == 0);
    snprintf(path, sizeof(path), "%s/secret", outside);
    write_file(path, "outside");
    snprintf(path, sizeof(path), "%s/secret", root);
    write_file(path, "inside");
    snprintf(path, sizeof(path), "%s/sub", root);
    CHECK(mkdir(path, 0755) == 0);
    // Links that would leave the root on the host.
    snprintf(path, sizeof(path), "%s/absolute", root);
    CHECK(symlink("/secret", path) == 0);
    snprintf(path, sizeof(path), "%s/sub/up", root);
    CHECK(symlink("../../secret", path) == 0);
    snprintf(path, sizeof(path), "%s/sub/loop", root);
    CHECK(symlink("loop", path) == 0);
    snprintf(path, sizeof(path), "%s/escape", root);
    CHECK(symlink(outside, path) == 0);
}

static void cleanup(void) {
    char command[600];
    snprintf(command, sizeof(command), "rm -rf '%s'", outside);
    CHECK(system(command) == 0);
}

static int list_has(void *context, const char *name, uint64_t ino, uint8_t type) {
    (void)ino, (void)type;
    const char **wanted = context;
    if (!strncmp(name, ".vu~", 4)) wanted[1] = name; // a staging name shown: wrong
    if (!strcmp(name, wanted[0])) wanted[0] = "";
    return 0;
}

// hostfs over the directory (core/fs/hostfs.h): a file made for an owner other than the standard
// user has its record when it has its name, and the names create builds under never show.
static void check_hostfs(DirFs *fs) {
    KernelHostfs host;
    KernelFsNode top = dir_fs_root(fs);
    kernel_hostfs_init(&host, &dir_fs_hostfs, fs, top, NULL, NULL);
    const KernelFsOps *ops = kernel_hostfs_ops(&host);
    const KernelNewOwner alice = {.uid = 1000, .gid = 1000};
    KernelOwner record;
    CHECK_EQ(ops->mkdir(&host, top, "owned", 0700, &alice), 0);
    CHECK_EQ(dir_fs_hostfs.read_record(fs, top, "owned", &record), 1);
    CHECK_EQ(record.uid, 1000);
    CHECK_EQ(ops->mkdir(&host, top, "owned", 0700, &alice), -LINUX_EEXIST);
    KernelOpened opened;
    CHECK_EQ(ops->open(&host, top, "owned/file", KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0600, &alice, &opened), 0);
    CHECK(opened.resource.ops->write(opened.resource.metadata, "x", 1, KOPEN_WRONLY) == 1);
    kernel_opened_release(&opened);
    CHECK_EQ(dir_fs_hostfs.read_record(fs, top, "owned/file", &record), 1);
    CHECK_EQ(record.gid, 1000);
    CHECK_EQ(ops->open(&host, top, "owned/file", KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0600, &alice, &opened),
             -LINUX_EEXIST);
    // Without O_EXCL the file there opens, as it is.
    CHECK_EQ(ops->open(&host, top, "owned/file", KOPEN_RDONLY | KOPEN_CREAT, 0600, &alice, &opened), 0);
    char byte = 0;
    CHECK(opened.resource.ops->read(opened.resource.metadata, &byte, 1, KOPEN_RDONLY) == 1 && byte == 'x');
    kernel_opened_release(&opened);
    // The standard user's file needs no record.
    CHECK_EQ(ops->mkdir(&host, top, "plain", 0755, NULL), 0);
    CHECK_EQ(dir_fs_hostfs.read_record(fs, top, "plain", &record), 0);
    // No listing shows where create built them.
    const char *wanted[2] = {"owned", NULL};
    CHECK_EQ(kernel_fs_list(ops, &host, top, list_has, wanted), 0);
    CHECK(!*wanted[0]);
    CHECK(wanted[1] == NULL);
}

// The root's staging directory (record_create) is the host user's own or none: one another user
// made (a run as root before, 0700) is left alone, and the file is built in its own directory.
static void check_foreign_staging(void) {
    if (geteuid() != 0) {
        printf("check_foreign_staging: skipped, needs root to give a directory to another user\n");
        return;
    }
    char other[600], staging[700];
    snprintf(other, sizeof(other), "%s/other", outside);
    snprintf(staging, sizeof(staging), "%s/.vu~staging", other);
    CHECK(mkdir(other, 0755) == 0);
    CHECK(mkdir(staging, 0700) == 0);
    CHECK(chown(staging, 4242, 4242) == 0);
    struct stat before, after;
    CHECK(stat(staging, &before) == 0);
    DirFs fs;
    CHECK_EQ(dir_fs_init(&fs, other, NULL), 0);
    KernelHostfs host;
    KernelFsNode top = dir_fs_root(&fs);
    kernel_hostfs_init(&host, &dir_fs_hostfs, &fs, top, NULL, NULL);
    const KernelNewOwner alice = {.uid = 1000, .gid = 1000};
    CHECK_EQ(kernel_hostfs_ops(&host)->mkdir(&host, top, "owned", 01777, &alice), 0);
    KernelOwner record;
    CHECK_EQ(dir_fs_hostfs.read_record(&fs, top, "owned", &record), 1);
    CHECK_EQ(record.uid, 1000);
    CHECK(stat(staging, &after) == 0);
    CHECK(before.st_mtim.tv_sec == after.st_mtim.tv_sec && before.st_mtim.tv_nsec == after.st_mtim.tv_nsec);
    dir_fs_destroy(&fs);
}

int main(void) {
    setup();
    DirFs fs;
    CHECK_EQ(dir_fs_init(&fs, root, NULL), 0);
    CHECK(fs.confined);
    KernelFsNode top = dir_fs_root(&fs);
    int error;

    CHECK(!strcmp(contents(&fs, top, "secret", &error), "inside"));
    // An absolute target starts at the file system's root, a relative one stops there.
    CHECK(!strcmp(contents(&fs, top, "absolute", &error), "inside"));
    CHECK(!strcmp(contents(&fs, top, "sub/up", &error), "inside"));
    CHECK(!strcmp(contents(&fs, top, "escape/secret", &error), ""));
    CHECK_EQ(error, -LINUX_ENOENT); // the link names <root>/tmp/dir_fs.*, which does not exist
    contents(&fs, top, "sub/loop", &error);
    CHECK_EQ(error, -LINUX_ELOOP);
    KernelOpened opened;
    CHECK_EQ(dir_fs_ops.open(&fs, top, "absolute", KOPEN_RDONLY | KOPEN_NOFOLLOW, 0, NULL, &opened), -LINUX_ELOOP);

    KernelStat status;
    CHECK_EQ(dir_fs_ops.stat(&fs, top, "sub/missing", 1, &status), -LINUX_ENOENT);
    CHECK_EQ(dir_fs_ops.stat(&fs, top, "escape/secret", 1, &status), -LINUX_ENOENT);
    CHECK_EQ(dir_fs_ops.stat(&fs, top, "sub/../secret", 1, &status), 0);
    CHECK_EQ(dir_fs_ops.stat(&fs, top, "sub/up", 1, &status), 0);
    CHECK_EQ(status.mode & 0170000, 0120000);
    char target[64];
    CHECK_EQ(dir_fs_ops.readlink(&fs, top, "sub/up", target, sizeof(target)), 12);

#if defined(__APPLE__) && defined(O_NOFOLLOW_ANY)
    // A whole open can answer both regular files and misses with
    // O_NOFOLLOW. Links anywhere still require the component walker.
    KernelFsLink link;
    uint64_t flags = KOPEN_RDONLY | KOPEN_NOFOLLOW | KOPEN_NONBLOCK;
    int whole = dir_fs_ops.open_whole(&fs, top, "secret", flags, &opened, &link);
    CHECK_EQ(whole, 0);
    if (!whole) kernel_opened_release(&opened);
    CHECK_EQ(dir_fs_ops.open_whole(&fs, top, "sub/missing", flags, &opened, &link), -LINUX_ENOENT);
    CHECK_EQ(dir_fs_ops.open_whole(&fs, top, "sub/up", flags, &opened, &link), KERNEL_FS_WALK);
    CHECK_EQ(dir_fs_ops.open_whole(&fs, top, "escape/secret", flags, &opened, &link), KERNEL_FS_WALK);
#endif

    // A directory opened inside is a node to start from, and describes itself inside.
    CHECK_EQ(dir_fs_ops.open(&fs, top, "sub", KOPEN_RDONLY | KOPEN_DIRECTORY, 0, NULL, &opened), 0);
    KernelFsNode sub;
    CHECK_EQ(dir_fs_ops.node_of(&fs, &opened.resource, &sub), 0);
    char described[256];
    CHECK_EQ(dir_fs_ops.describe(&fs, sub, described, sizeof(described)), 0);
    CHECK(!strcmp(described, "/sub"));
    CHECK_EQ(dir_fs_ops.describe_file(&fs, &opened.resource, described, sizeof(described)), 0);
    CHECK(!strcmp(described, "/sub"));
    char listing[4096];
    int64_t size = opened.resource.ops->getdents(opened.resource.metadata, listing, sizeof(listing));
    CHECK(size > 0); // ".", "..", "up", "loop"
    kernel_opened_release(&opened);
    CHECK(!strcmp(contents(&fs, sub, "up", &error), "inside"));

    // Changes stay inside, and rename and link work across directories.
    CHECK_EQ(dir_fs_ops.mkdir(&fs, sub, "made", 0700, NULL), 0);
    CHECK_EQ(dir_fs_ops.rename(&fs, top, "secret", sub, "made/moved", 0), 0);
    CHECK(!strcmp(contents(&fs, top, "sub/made/moved", &error), "inside"));
    CHECK_EQ(dir_fs_ops.rename(&fs, top, "sub/made/moved", top, "absolute", KERNEL_RENAME_NOREPLACE), -LINUX_EEXIST);
    CHECK_EQ(dir_fs_ops.link(&fs, sub, "made/moved", top, "linked", 0), 0);
    CHECK_EQ(dir_fs_ops.unlink(&fs, top, "sub/made", 1), -LINUX_ENOTEMPTY);
    CHECK_EQ(dir_fs_ops.unlink(&fs, top, "sub/made/moved", 0), 0);
    CHECK_EQ(dir_fs_ops.unlink(&fs, top, "sub/made", 1), 0);
    CHECK(!strcmp(contents(&fs, top, "linked", &error), "inside"));

    // A start directory moved out of the root cannot climb back to the host.
    char from[600], to[600];
    snprintf(from, sizeof(from), "%s/sub", root);
    snprintf(to, sizeof(to), "%s/moved-out", outside);
    CHECK(rename(from, to) == 0);
    CHECK(!strcmp(contents(&fs, sub, "../secret", &error), ""));
    CHECK(error != 0);
    CHECK_EQ(dir_fs_ops.describe(&fs, sub, described, sizeof(described)), -LINUX_ENOENT);
    dir_fs_ops.node_release(&fs, sub);

    check_hostfs(&fs);
    dir_fs_destroy(&fs);
    check_foreign_staging();
    cleanup();
    return check_result();
}
