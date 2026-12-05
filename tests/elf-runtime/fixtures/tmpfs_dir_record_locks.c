#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void require(int condition, const char *check) {
    if (!condition) {
        fprintf(stderr, "%s failed (errno %d)\n", check, errno);
        exit(1);
    }
}

static int lock_op(int fd, int command, short type) {
    struct flock lock = {.l_type = type, .l_whence = SEEK_SET, .l_len = 1};
    return fcntl(fd, command, &lock);
}

static void expect_lock(int fd, int command, short type, pid_t pid) {
    struct flock query = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    require(!fcntl(fd, command, &query), "query directory lock");
    require(query.l_type == type && (type == F_UNLCK || query.l_pid == pid), "directory lock type and owner");
}

static void expect_entry(int fd, const char *name) {
    // All names used here fit in a single 24-byte linux_dirent64 record.
    struct {
        uint64_t ino;
        int64_t offset;
        uint16_t length;
        uint8_t type;
        char name[5];
    } entry;
    require(syscall(SYS_getdents64, fd, &entry, sizeof(entry)) == sizeof(entry) &&
            entry.length == sizeof(entry) && !strcmp(entry.name, name), "read next shared directory entry");
}

static void check_posix(int fd, const char *path) {
    require(!lock_op(fd, F_SETLK, F_RDLCK), "set directory POSIX read lock");
    require(lock_op(fd, F_SETLK, F_WRLCK) == -1 && errno == EBADF, "reject record write lock on read-only directory");
    expect_entry(fd, ".");
    pid_t parent = getpid();
    pid_t child = fork();
    require(child >= 0, "fork directory observer");
    if (!child) {
        expect_lock(fd, F_GETLK, F_RDLCK, parent);
        expect_entry(fd, "..");
        require(!close(fd), "child closes inherited directory FD");
        _exit(0);
    }
    int status;
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status), "child checks");
    expect_entry(fd, "x");
    expect_lock(fd, F_OFD_GETLK, F_RDLCK, parent);
    int alias = open(path, O_RDONLY | O_DIRECTORY);
    require(alias >= 0 && !close(alias), "close independent open of directory");
    expect_lock(fd, F_OFD_GETLK, F_UNLCK, 0);
}

static int transfer_fd(int socket, int fd) {
    char byte = 'x';
    struct iovec data = {.iov_base = &byte, .iov_len = 1};
    union { struct cmsghdr aligned; char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = control.bytes,
                              .msg_controllen = sizeof(control.bytes)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    if (fd >= 0) {
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(fd));
        memcpy(CMSG_DATA(header), &fd, sizeof(fd));
        require(sendmsg(socket, &message, 0) == 1, "queue directory FD");
        return 0;
    }
    require(recvmsg(socket, &message, 0) == 1, "receive directory FD");
    header = CMSG_FIRSTHDR(&message);
    require(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
            header->cmsg_len >= CMSG_LEN(sizeof(fd)), "receive directory right");
    memcpy(&fd, CMSG_DATA(header), sizeof(fd));
    return fd;
}

static void check_ofd(int fd, const char *path) {
    int observer = open(path, O_RDONLY | O_DIRECTORY), queue[2];
    require(observer >= 0 && !socketpair(AF_UNIX, SOCK_STREAM, 0, queue), "open OFD observer and rights queue");
    require(lseek(fd, 0, SEEK_SET) == 0, "rewind directory");
    expect_entry(fd, ".");
    require(!lock_op(fd, F_OFD_SETLK, F_RDLCK), "set directory OFD lock");
    transfer_fd(queue[0], fd);
    require(!close(fd), "close sending directory FD");
    expect_lock(observer, F_GETLK, F_RDLCK, -1);
    int received = transfer_fd(queue[1], -1);
    require(received >= 0, "install directory FD");
    expect_entry(received, "..");
    require(!lock_op(received, F_OFD_SETLK, F_UNLCK), "received description unlocks its OFD lock");
    expect_lock(observer, F_GETLK, F_UNLCK, 0);
    require(!lock_op(received, F_OFD_SETLK, F_RDLCK), "lock directory again");
    transfer_fd(queue[0], received);
    require(!close(received), "queue holds last reference");
    expect_lock(observer, F_GETLK, F_RDLCK, -1);
    require(!close(queue[1]) && !close(queue[0]), "discard unread directory right");
    expect_lock(observer, F_GETLK, F_UNLCK, 0);
    require(!unlinkat(observer, "x", 0) && !close(observer), "remove directory entry");
}

static void check_exec(int fd) {
    require(lseek(fd, 0, SEEK_SET) == 0, "rewind before exec");
    expect_entry(fd, ".");
    require(!lock_op(fd, F_OFD_SETLK, F_RDLCK), "lock description before exec");
    char number[24];
    snprintf(number, sizeof(number), "%d", fd);
    char *const args[] = {"tmpfs-dir-record-locks", "exec-check", number, NULL};
    pid_t child = vfork();
    if (!child) {
        execv("/proc/self/exe", args);
        _exit(127);
    }
    require(child > 0, "start vfork exec");
    int status;
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status), "exec directory checks");
    expect_entry(fd, "x");
    require(!lock_op(fd, F_OFD_SETLK, F_UNLCK), "unlock shared description after exec");
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "exec-check")) {
        int fd = atoi(argv[2]);
        expect_lock(fd, F_GETLK, F_RDLCK, -1);
        expect_entry(fd, "..");
        return 0;
    }
    char directory[] = "/dev/shm/vmia-dir-lock.XXXXXX";
    require(mkdtemp(directory) != NULL, "create tmpfs directory");
    int fd = open(directory, O_RDONLY | O_DIRECTORY);
    require(fd >= 0, "open directory");
    int entry = openat(fd, "x", O_WRONLY | O_CREAT | O_EXCL, 0600);
    require(entry >= 0 && !close(entry), "create directory entry");
    check_posix(fd, directory);
    check_exec(fd);
    check_ofd(fd, directory);
    require(!rmdir(directory), "remove directory");
    puts("tmpfs directory locks and offsets followed their owners");
    return 0;
}
