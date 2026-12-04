#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void check(int condition, const char *operation) {
    if (condition) return;
    perror(operation);
    exit(1);
}

static void write_all(int fd, const char *buffer, size_t size) {
    while (size) {
        ssize_t count = write(fd, buffer, size);
        check(count > 0, "write");
        buffer += count;
        size -= (size_t)count;
    }
}

static void ready(const char *line) {
    write_all(STDOUT_FILENO, line, strlen(line));
    char go;
    check(read(STDIN_FILENO, &go, 1) == 1, "wait for peer");
}

static void check_link(const char *path, const char *target) {
    char buffer[256];
    ssize_t size = readlink(path, buffer, sizeof(buffer));
    check(size == (ssize_t)strlen(target) && !memcmp(buffer, target, (size_t)size), path);
}

static void check_guest_mounts(void) {
    DIR *root = opendir("/");
    check(root != NULL, "open guest root directory");
    unsigned mounts = 0;
    struct dirent *entry;
    while ((entry = readdir(root))) {
        if (!strcmp(entry->d_name, "root")) mounts |= 1;
        if (!strcmp(entry->d_name, "tmp")) mounts |= 2;
    }
    check(mounts == 3 && !closedir(root), "enumerate guest mount points");
}

static void check_long_paths(int directory) {
    char component[97];
    memset(component, 'd', sizeof(component) - 1);
    component[sizeof(component) - 1] = 0;
    char prefix[1300] = "/root/versions";
    int level = dup(directory);
    check(level >= 0, "dup directory for long path");
    for (int depth = 0; depth < 12; ++depth) {
        check(!mkdirat(level, component, 0700), "mkdir long path component");
        int next = openat(level, component, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        check(next >= 0 && !close(level), "descend through directory fd");
        level = next;
        strcat(prefix, "/");
        strcat(prefix, component);
    }
    int file = openat(level, "before", O_WRONLY | O_CREAT | O_EXCL, 0600);
    check(file >= 0 && !close(file), "create at long descendant");
    char old[1400], new[1400];
    snprintf(old, sizeof(old), "%s/before", prefix);
    snprintf(new, sizeof(new), "%s/after", prefix);
    check(!renameat(AT_FDCWD, old, AT_FDCWD, new), "rename with long absolute paths");
    struct stat info;
    check(!stat(new, &info) && S_ISREG(info.st_mode), "stat long absolute path");
    check(!unlinkat(level, "after", 0) && !close(level), "unlink long descendant");
}

static void publish(void) {
    check_guest_mounts();
    check(mkdirat(AT_FDCWD, "/root/versions.stage", 0755) == 0, "mkdir versions");
    int directory = open("/root/versions.stage", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    check(directory >= 0, "open directory");
    int held = dup(directory);
    check(held >= 0 && close(directory) == 0, "dup directory");
    check(fchdir(held) == 0, "fchdir");
    check(renameat(AT_FDCWD, "/root/versions.stage", AT_FDCWD, "/root/versions") == 0, "rename open directory");
    char path[256];
    check(getcwd(path, sizeof(path)) && !strcmp(path, "/root/versions"), "getcwd after rename");
    snprintf(path, sizeof(path), "/proc/self/fd/%d", held);
    check_link(path, "/root/versions");
    struct stat opened, resolved;
    check(!fstat(held, &opened) && !fstatat(held, ".", &resolved, 0) && opened.st_ino == resolved.st_ino,
          "fstatat relative to moved directory");
    check(!stat("..", &resolved) && !stat("/root", &opened) && opened.st_ino == resolved.st_ino,
          "parent after rename");
    check(!stat("../..", &resolved) && !stat("/", &opened) && opened.st_ino == resolved.st_ino,
          "parent across mount");
    check_long_paths(held);
    check(!mkdirat(held, "cleanup", 0700) && unlinkat(held, "cleanup", 0) == -1 && errno == EISDIR &&
          !unlinkat(held, "cleanup", AT_REMOVEDIR), "directory removal uses Linux errno");

    int old = openat(held, "current", O_WRONLY | O_CREAT | O_EXCL, 0644);
    check(old >= 0, "create old version");
    write_all(old, "old", 3);
    check(!close(old), "close old version");
    int temporary = openat(held, ".pending", O_WRONLY | O_CREAT | O_EXCL, 0600);
    check(temporary >= 0, "create exclusive staging file");
    check(openat(held, ".pending", O_WRONLY | O_CREAT | O_EXCL, 0600) == -1 && errno == EEXIST,
          "exclusive staging collision");
    int source = open("/probe", O_RDONLY);
    check(source >= 0, "open ELF payload");
    int reference = open("/probe", O_PATH | O_CLOEXEC);
    char invalid;
    check(reference >= 0 && !fstat(reference, &resolved) && S_ISREG(resolved.st_mode) &&
          (fcntl(reference, F_GETFL) & O_PATH) && read(reference, &invalid, 1) == -1 && errno == EBADF &&
          !close(reference), "path descriptor metadata without data access");
    check(fchmod(source, 0755) == -1 && errno == EROFS, "read-only mount chmod through FD");
    char buffer[4096];
    ssize_t count;
    while ((count = read(source, buffer, sizeof(buffer))) > 0) write_all(temporary, buffer, (size_t)count);
    check(count == 0 && !close(source), "copy ELF payload");
    check(!fchmod(temporary, 0700), "set staging mode through FD");
    check(!fchmodat(held, ".pending", 0755, 0), "set executable mode");
    const struct timespec times[2] = {{1700000000, 0}, {1700000001, 0}};
    check(!utimensat(held, ".pending", times, 0) && !fstat(temporary, &resolved) &&
          resolved.st_mtim.tv_sec == times[1].tv_sec, "set timestamps relative to directory FD");
    check(!fsync(temporary) && !close(temporary), "sync executable");
    check(!symlinkat("versions/current", AT_FDCWD, "/root/claude"), "create launcher symlink");
    check_link("/root/claude", "versions/current");
    check(open("/root/claude", O_RDONLY | O_NOFOLLOW) == -1 && errno == ELOOP, "no-follow open");

    int scratch = open("/tmp/vfs-installed", O_WRONLY | O_CREAT | O_EXCL, 0600);
    check(scratch >= 0 && !close(scratch), "create scratch marker");
    check(renameat(held, ".pending", AT_FDCWD, "/tmp/cross-mount") == -1 && errno == EXDEV,
          "reject cross-mount rename");
    check(open("/readonly/new", O_WRONLY | O_CREAT, 0600) == -1 && errno == EROFS, "read-only rootfs");
    check(!symlinkat("/readonly/marker", held, "root-link"), "create link to read-only mount");
    check(openat(held, "root-link", O_WRONLY | O_TRUNC) == -1 && errno == EROFS, "follow link across mount");

    ready("staged\n");
    check(!renameat(held, ".pending", held, "current"), "publish executable by rename");
    check(!unlinkat(held, "root-link", 0), "unlink relative to old dirfd");
    check(!fsync(held), "sync parent directory");
    check(!close(held), "close directory");
}

static void observe(void) {
    int old = open("/root/claude", O_RDONLY);
    check(old >= 0, "open old version");
    check(access("/tmp/vfs-installed", F_OK) == 0, "read peer scratch marker");
    ready("observing\n");
    char data[4];
    check(read(old, data, sizeof(data)) == 3 && !memcmp(data, "old", 3), "old open file after rename");
    check(!close(old), "close old open file");
    execl("/root/claude", "claude", "payload", (char *)NULL);
    check(0, "exec new installation");
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "publish")) publish();
    else if (!strcmp(argv[1], "observe")) observe();
    else if (!strcmp(argv[1], "payload")) {
        check_link("/proc/self/exe", "/root/versions/current");
        puts("installed ELF is running");
    }
    else if (!strcmp(argv[1], "restarted")) {
        check(access("/tmp/vfs-installed", F_OK) == -1 && errno == ENOENT, "scratch gone after restart");
        execl("/root/claude", "claude", "payload", (char *)NULL);
        check(0, "exec persistent installation");
    } else return 2;
    return 0;
}
