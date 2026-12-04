// A host directory as a guest file system (host/posix/dir_fs.c): the guest cannot leave it, by
// "..", by symbolic links or by a directory moved out of it; and what it opens are host files.

#include "check.h"
#include "dir_fs.h"
#include "errno_map.h"
#include "host_file.h"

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
    fclose(file);
}

// What the file at `path` inside the file system holds, "" when it cannot be opened.
static const char *contents(DirFs *fs, KernelFsNode dir, const char *path, int *error) {
    static char text[64];
    text[0] = 0;
    KernelOpened opened;
    *error = dir_fs_ops.open(fs, dir, path, KOPEN_RDONLY, 0, &opened);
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
    CHECK_EQ(dir_fs_ops.open(&fs, top, "absolute", KOPEN_RDONLY | KOPEN_NOFOLLOW, 0, &opened), -LINUX_ELOOP);

    KernelStat status;
    CHECK_EQ(dir_fs_ops.stat(&fs, top, "sub/up", 1, &status), 0);
    CHECK_EQ(status.mode & 0170000, 0120000);
    char target[64];
    CHECK_EQ(dir_fs_ops.readlink(&fs, top, "sub/up", target, sizeof(target)), 12);

    // A directory opened inside is a node to start from, and describes itself inside.
    CHECK_EQ(dir_fs_ops.open(&fs, top, "sub", KOPEN_RDONLY | KOPEN_DIRECTORY, 0, &opened), 0);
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
    CHECK_EQ(dir_fs_ops.mkdir(&fs, sub, "made", 0700), 0);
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

    dir_fs_destroy(&fs);
    cleanup();
    return check_result();
}
