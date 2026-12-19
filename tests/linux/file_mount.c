// An open file keeps the mount it was opened through, as Linux's struct file keeps f_path.mnt
// (runtime/refactor/03-files.md, "打开的文件记得它的挂载"): statx of the descriptor
// (AT_EMPTY_PATH) and /proc/self/fdinfo report that mount's id, a bind mount's own and not its
// source's, whether the file is the mount's root, and the same after a lazy unmount took the
// mount out of the tree. A magic link (/proc/self/exe, /proc/self/fd/N) opens its file anew, with
// an offset of its own, and a vfork child runs a program from a tmpfs mounted after the instance
// began. Runs as root (it mounts); the host kernel runs it natively too.
// Prints "ok NAME" or "FAIL NAME: DETAIL" per check, then PASSED when all held.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef STATX_MNT_ID
#define STATX_MNT_ID 0x1000U
#endif
#ifndef STATX_ATTR_MOUNT_ROOT
#define STATX_ATTR_MOUNT_ROOT 0x2000
#endif

static int failures;

static void check(const char *name, int ok, const char *detail) {
    if (ok) printf("ok %s\n", name);
    else printf("FAIL %s: %s\n", name, detail), ++failures;
}

typedef struct {
    uint64_t id;
    int root, known;
} Place;

// Linux's struct statx, which musl's lacks stx_mnt_id of: the fields this reads, at their offsets.
typedef struct {
    uint32_t mask, blksize;
    uint64_t attributes;
    uint8_t middle[0x90 - 0x10];
    uint64_t mnt_id;
    uint8_t rest[0x100 - 0x98];
} Statx;

static Place place_of(int dirfd, const char *path, int flags) {
    Statx value;
    memset(&value, 0, sizeof(value));
    if (syscall(SYS_statx, dirfd, path, flags, 0x7ffU | STATX_MNT_ID, &value)) return (Place){0};
    return (Place){value.mnt_id, (value.attributes & STATX_ATTR_MOUNT_ROOT) != 0, (value.mask & STATX_MNT_ID) != 0};
}

static Place place_of_fd(int fd) { return place_of(fd, "", AT_EMPTY_PATH); }

// The mnt_id line of /proc/self/fdinfo/FD, or 0.
static uint64_t fdinfo_mount(int fd) {
    char name[64], text[512];
    snprintf(name, sizeof(name), "/proc/self/fdinfo/%d", fd);
    int info = open(name, O_RDONLY);
    if (info < 0) return 0;
    ssize_t length = read(info, text, sizeof(text) - 1);
    close(info);
    if (length <= 0) return 0;
    text[length] = 0;
    const char *line = strstr(text, "mnt_id:");
    return line ? strtoull(line + 7, NULL, 10) : 0;
}

static void same_place(const char *name, Place by_path, Place by_fd) {
    char detail[128];
    snprintf(detail, sizeof(detail), "path %llu (known %d), descriptor %llu (known %d)",
             (unsigned long long)by_path.id, by_path.known, (unsigned long long)by_fd.id, by_fd.known);
    check(name, by_path.known && by_fd.known && by_path.id == by_fd.id, detail);
}

// Bytes read from `fd` to its end.
static long read_all(int fd) {
    char buffer[65536];
    long total = 0;
    ssize_t got;
    while ((got = read(fd, buffer, sizeof(buffer))) > 0) total += got;
    return got < 0 ? -1 : total;
}

// A magic link names an open file, and opening it opens that file again: a new open file
// description, at offset 0 with the flags asked for, not the one the link names.
static void magic_link_opens(const char *dir) {
    int first = open("/proc/self/exe", O_RDONLY), second = -1;
    long whole = first < 0 ? -1 : read_all(first);
    if (first >= 0) second = open("/proc/self/exe", O_RDONLY);
    check("exe-new-description", whole > 0 && second >= 0 && lseek(second, 0, SEEK_CUR) == 0 && read_all(second) == whole,
          "a second open of /proc/self/exe shares the first's offset");
    if (first >= 0) close(first);
    if (second >= 0) close(second);
    char path[256], magic[64];
    snprintf(path, sizeof(path), "%s/linked", dir);
    int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    check("fd-link-made", fd >= 0 && write(fd, "0123456789", 10) == 10, "write");
    snprintf(magic, sizeof(magic), "/proc/self/fd/%d", fd);
    int again = open(magic, O_RDONLY);
    char byte = 0;
    check("fd-link-new-description",
          again >= 0 && lseek(fd, 0, SEEK_CUR) == 10 && read(again, &byte, 1) == 1 && byte == '0' &&
              lseek(fd, 0, SEEK_CUR) == 10 && (fcntl(again, F_GETFL) & O_ACCMODE) == O_RDONLY,
          "opening /proc/self/fd/N shares the open file");
    if (again >= 0) close(again);
    if (fd >= 0) close(fd);
    unlink(path);
}

// A vfork child execs a program on a tmpfs mounted after the instance began (a worker that starts
// the program for it must know that mount).
static void vfork_exec_from_tmpfs(const char *dir) {
    char program[256];
    snprintf(program, sizeof(program), "%s/program", dir);
    int in = open("/proc/self/exe", O_RDONLY), out = open(program, O_CREAT | O_WRONLY | O_TRUNC, 0755);
    char buffer[65536];
    ssize_t got;
    int copied = in >= 0 && out >= 0;
    while (copied && (got = read(in, buffer, sizeof(buffer))) > 0) copied = write(out, buffer, (size_t)got) == got;
    if (in >= 0) close(in);
    if (out >= 0) close(out);
    check("vfork-program-copied", copied, "copy");
    fflush(stdout);
    pid_t child = vfork();
    if (child == 0) {
        execl(program, program, "child", (char *)NULL);
        _exit(127);
    }
    int status = 0;
    waitpid(child, &status, 0);
    check("vfork-exec-tmpfs", WIFEXITED(status) && WEXITSTATUS(status) == 0, "the program on the tmpfs did not run");
    unlink(program);
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "child")) return 0;
    char top[] = "/tmp/file-mount-XXXXXX";
    if (!mkdtemp(top)) return perror("mkdtemp"), 1;
    char source[128], bound[128], file[128], through[128];
    snprintf(source, sizeof(source), "%s/source", top);
    snprintf(bound, sizeof(bound), "%s/bound", top);
    snprintf(file, sizeof(file), "%s/f", source);
    snprintf(through, sizeof(through), "%s/f", bound);
    if (mkdir(source, 0755) || mkdir(bound, 0755)) return perror("mkdir"), 1;

    // A file of the root's own mount.
    char plain[128];
    snprintf(plain, sizeof(plain), "%s/plain", top);
    int fd = open(plain, O_CREAT | O_RDWR, 0644);
    if (fd < 0) return perror("open"), 1;
    same_place("root-file", place_of(AT_FDCWD, plain, 0), place_of_fd(fd));
    check("root-file-fdinfo", fdinfo_mount(fd) == place_of(AT_FDCWD, plain, 0).id, "fdinfo's mnt_id differs");
    close(fd);
    unlink(plain);

    if (mount("tmpfs", source, "tmpfs", 0, "")) return perror("mount tmpfs"), 1;
    if (mount(source, bound, NULL, MS_BIND, NULL)) return perror("mount bind"), 1;
    Place source_root = place_of(AT_FDCWD, source, 0), bound_root = place_of(AT_FDCWD, bound, 0);
    check("bind-own-id", source_root.known && bound_root.known && source_root.id != bound_root.id,
          "a bind mount has the id of its source");

    fd = open(file, O_CREAT | O_RDWR, 0644);
    int by_bind = open(through, O_RDWR);
    int root_dir = open(source, O_RDONLY | O_DIRECTORY);
    int bind_dir = open(bound, O_PATH | O_DIRECTORY);
    if (fd < 0 || by_bind < 0 || root_dir < 0 || bind_dir < 0) return perror("open"), 1;

    Place file_place = place_of_fd(fd), bind_place = place_of_fd(by_bind);
    same_place("tmpfs-file", place_of(AT_FDCWD, file, 0), file_place);
    same_place("bind-file", place_of(AT_FDCWD, through, 0), bind_place);
    check("bind-file-not-source", bind_place.id != file_place.id, "the file opened through the bind has the source's mount");
    check("file-not-root", !file_place.root && !bind_place.root, "a file below a mount's root is its root");
    Place dir_place = place_of_fd(root_dir), bind_dir_place = place_of_fd(bind_dir);
    same_place("mount-root-dir", source_root, dir_place);
    same_place("bind-root-dir", bound_root, bind_dir_place);
    check("mount-root-attr", dir_place.root && bind_dir_place.root, "a mount's root descriptor is no mount root");
    check("bind-fdinfo", fdinfo_mount(by_bind) == bound_root.id && fdinfo_mount(fd) == source_root.id,
          "fdinfo's mnt_id is not the mount the file was opened through");

    // A relative statx from a directory descriptor of the bind names the bind's mount.
    same_place("bind-relative", bound_root, place_of(bind_dir, "f", 0));

    // A lazy unmount takes the bind out of the tree; its open files keep it.
    if (umount2(bound, MNT_DETACH)) return perror("umount2"), 1;
    Place after = place_of_fd(by_bind);
    char detail[96];
    snprintf(detail, sizeof(detail), "before %llu, after %llu (known %d)", (unsigned long long)bind_place.id,
             (unsigned long long)after.id, after.known);
    check("detached-keeps-mount", after.known && after.id == bind_place.id, detail);
    check("detached-relative", place_of(bind_dir, "f", 0).id == bound_root.id, "a walk from the detached root left it");
    char bytes[4] = "abc";
    check("detached-io", pwrite(by_bind, bytes, 3, 0) == 3 && pread(fd, bytes, 3, 0) == 3 && !memcmp(bytes, "abc", 3),
          "the detached bind's file no longer reaches the tmpfs");

    // A magic link names the open file, and statx through it the mount that file was opened through.
    char magic[64];
    snprintf(magic, sizeof(magic), "/proc/self/fd/%d", fd);
    same_place("magic-link", file_place, place_of(AT_FDCWD, magic, 0));

    magic_link_opens(top);
    vfork_exec_from_tmpfs(bound);

    // A mount of its own, not a bind, detached the same way; a child that fork made sees it too.
    close(by_bind);
    close(bind_dir);
    close(root_dir);
    if (umount2(source, MNT_DETACH)) return perror("umount2"), 1;
    after = place_of_fd(fd);
    check("detached-tmpfs", after.known && after.id == file_place.id, "a lazily unmounted tmpfs's file lost its mount");
    pid_t child = fork();
    if (child == 0) {
        Place there = place_of_fd(fd);
        _exit(there.known && there.id == file_place.id && pread(fd, bytes, 3, 0) == 3 ? 0 : 1);
    }
    int status = 0;
    waitpid(child, &status, 0);
    check("detached-in-child", WIFEXITED(status) && WEXITSTATUS(status) == 0, "the child lost the detached mount");
    close(fd);
    rmdir(source);
    rmdir(bound);
    rmdir(top);
    if (failures) return 1;
    puts("PASSED");
    return 0;
}
