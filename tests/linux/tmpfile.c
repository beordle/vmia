// open(O_TMPFILE) and giving the unnamed file a name, in each directory the arguments name (by
// default a host directory, /tmp, which is the Linux worker's host's, and tmpfs, /dev/shm): host
// directories have them on every host (core/host_unnamed.h), tmpfs in core/. The host kernel runs it natively, which gives the expected
// lines (tests/linux/run.sh compares them with the worker's).
//
// What it checks, per directory: the file is in no listing of the directory; it is regular with no
// link and the mode asked; readlink of
// its magic link names the directory and "#" (an inode number, not printed) with " (deleted)";
// linkat of /proc/self/fd/N with AT_SYMLINK_FOLLOW names it, with what was written; a second link
// of it works too (it has a name now); AT_EMPTY_PATH links it for a caller with
// CAP_DAC_READ_SEARCH (EEXIST: the name is taken) and fails with ENOENT for one without; a file
// made with O_EXCL never gets a name (ENOENT); O_TMPFILE without write access is EINVAL; an
// unnamed file in a directory that is not one is ENOTDIR. The file passes over SCM_RIGHTS to a
// child, which reads it.

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/capability.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int send_fd(int channel, int fd) {
    char byte = 0, control[CMSG_SPACE(sizeof(int))] = {0};
    struct iovec vector = {&byte, 1};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control,
                             .msg_controllen = sizeof(control)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(header), &fd, sizeof(fd));
    return sendmsg(channel, &message, 0) == 1 ? 0 : -errno;
}

static int receive_fd(int channel) {
    char byte, control[CMSG_SPACE(sizeof(int))];
    struct iovec vector = {&byte, 1};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control,
                             .msg_controllen = sizeof(control)};
    if (recvmsg(channel, &message, 0) != 1) return -1;
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    int fd;
    if (!header || header->cmsg_type != SCM_RIGHTS) return -1;
    memcpy(&fd, CMSG_DATA(header), sizeof(fd));
    return fd;
}

static int result(int value) { return value < 0 ? -errno : value; }

// linkat(fd, "", AT_EMPTY_PATH) links the open file itself: before Linux 6.10 only a caller with
// CAP_DAC_READ_SEARCH may (-ENOENT otherwise); since 6.10 also the caller whose credentials opened
// it. Each side answers as the Linux it says it is (uname), so a host and a guest of different
// releases agree: "as its release" when the answer is the one that release gives.
static int may_link_open_file(void) {
    struct __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
    struct __user_cap_data_struct data[2] = {{0}};
    if (syscall(SYS_capget, &header, data) == 0 && (data[0].effective & (1u << CAP_DAC_READ_SEARCH))) return 1;
    struct utsname name;
    int major = 0, minor = 0;
    if (uname(&name) == 0) sscanf(name.release, "%d.%d", &major, &minor);
    return major > 6 || (major == 6 && minor >= 10);
}

static void report_link_empty(int value) {
    int expected = may_link_open_file() ? -EEXIST : -ENOENT; // the name exists already
    if (value == expected) printf("  linkat empty as its release\n");
    else printf("  linkat empty %d\n", value);
}

// How many entries the directory lists.
static int entries(const char *dir) {
    DIR *listing = opendir(dir);
    int count = 0;
    if (!listing) return -1;
    while (readdir(listing)) ++count;
    closedir(listing);
    return count;
}

static void check_in(const char *dir) {
    int before = entries(dir);
    int fd = open(dir, O_TMPFILE | O_RDWR, 0640);
    printf("  open %s\n", fd >= 0 ? "ok" : strerror(errno));
    if (fd < 0) return;
    printf("  listed the same %d\n", entries(dir) == before);
    struct stat status;
    fstat(fd, &status);
    printf("  write %zd nlink %lu mode %o\n", write(fd, "hello", 5), (unsigned long)status.st_nlink,
           status.st_mode);

    char link[64], target[512];
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    ssize_t length = readlink(link, target, sizeof(target) - 1);
    target[length > 0 ? length : 0] = 0;
    char *hash = strchr(target, '#'), *space = hash ? strchr(hash, ' ') : NULL;
    size_t prefix = strlen(dir) + 1;
    printf("  readlink %s#N%s\n", hash && (size_t)(hash - target) == prefix && !strncmp(target, dir, prefix - 1)
                                      ? "DIR/" : "?", space ? space : "");

    // A child reads it through SCM_RIGHTS, from the start.
    int pair[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    pid_t pid = fork();
    if (pid == 0) {
        int received = receive_fd(pair[1]);
        char bytes[8] = {0};
        _exit(received >= 0 && pread(received, bytes, 5, 0) == 5 && !strcmp(bytes, "hello") ? 0 : 1);
    }
    int sent = send_fd(pair[0], fd), code;
    waitpid(pid, &code, 0);
    printf("  scm_rights send %d child %d\n", sent, WIFEXITED(code) ? WEXITSTATUS(code) : -1);
    close(pair[0]);
    close(pair[1]);

    char name[256], second[256];
    snprintf(name, sizeof(name), "%s/tmpfile-test.%d", dir, (int)getpid());
    snprintf(second, sizeof(second), "%s/tmpfile-test2.%d", dir, (int)getpid());
    printf("  linkat follow %d\n", result(linkat(AT_FDCWD, link, AT_FDCWD, name, AT_SYMLINK_FOLLOW)));
    printf("  linkat again %d\n", result(linkat(AT_FDCWD, link, AT_FDCWD, second, AT_SYMLINK_FOLLOW)));
    printf("  linkat nofollow %d\n", result(linkat(AT_FDCWD, link, AT_FDCWD, second, 0)));
    report_link_empty(result(linkat(fd, "", AT_FDCWD, name, AT_EMPTY_PATH)));
    fstat(fd, &status);
    struct stat named;
    int found = stat(name, &named);
    printf("  named %d size %ld nlink %lu same %d\n", result(found), found ? -1L : (long)named.st_size,
           (unsigned long)status.st_nlink, !found && named.st_ino == status.st_ino);
    unlink(name);
    unlink(second);
    close(fd);

    int exclusive = open(dir, O_TMPFILE | O_WRONLY | O_EXCL, 0600);
    snprintf(link, sizeof(link), "/proc/self/fd/%d", exclusive);
    printf("  excl linkat %d\n", result(linkat(AT_FDCWD, link, AT_FDCWD, name, AT_SYMLINK_FOLLOW)));
    if (exclusive >= 0) close(exclusive);
    printf("  rdonly %d\n", result(open(dir, O_TMPFILE | O_RDONLY, 0600)));
    printf("  creat %d\n", result(open(dir, O_TMPFILE | O_CREAT | O_RDWR, 0600)));
}

// Each check works in a directory of its own below `parent`: other programs (a CI runner's other
// tests) add and remove files in /tmp while it counts the entries.
static void check(const char *parent) {
    printf("%s:\n", parent);
    char dir[200];
    snprintf(dir, sizeof(dir), "%s/tmpfile.XXXXXX", parent);
    if (!mkdtemp(dir)) {
        printf("  mkdtemp %s\n", strerror(errno));
        return;
    }
    check_in(dir);
    rmdir(dir);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    umask(022);
    if (argc < 2) {
        check("/tmp");
        check("/dev/shm");
    }
    for (int i = 1; i < argc; ++i) check(argv[i]);
    printf("notdir %d\n", result(open("/proc/self/exe", O_TMPFILE | O_RDWR, 0600)));
    printf("DONE\n");
    return 0;
}
