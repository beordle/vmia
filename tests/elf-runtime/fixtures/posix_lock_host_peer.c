// A native host process and the guest contend for locks on the same host inode.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { HOST_BYTE = 0, GUEST_BYTE = 64, OFD_BYTE = 128 };

static int lock_byte(int fd, int command, off_t start) {
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = start, .l_len = 1};
    return fcntl(fd, command, &lock);
}

static int conflicts(int fd, int command, off_t byte) {
    return lock_byte(fd, command, byte) < 0 && (errno == EACCES || errno == EAGAIN);
}

static int expect_owner(int fd, off_t start, short type, int ofd) {
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = start, .l_len = 1};
    return fcntl(fd, F_GETLK, &lock) == 0 && lock.l_type == type &&
           (type == F_UNLCK || (ofd ? lock.l_pid == -1 : lock.l_pid > 0));
}

static int receive(int fd, char expected) {
    struct pollfd ready = {.fd = fd, .events = POLLIN};
    char byte;
    return poll(&ready, 1, 8000) == 1 && read(fd, &byte, 1) == 1 && byte == expected;
}

static int guest(const char *path) {
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0 || !conflicts(fd, F_SETLK, HOST_BYTE) || !conflicts(fd, F_OFD_SETLK, HOST_BYTE) ||
        lock_byte(fd, F_SETLK, GUEST_BYTE) || lock_byte(fd, F_OFD_SETLK, OFD_BYTE)) {
        fputs("guest did not contend with the native POSIX lock or acquire its own locks\n", stderr);
        return 1;
    }
    if (write(STDOUT_FILENO, "l", 1) != 1 || !receive(STDIN_FILENO, 'c')) return 1;
    int alias = dup(fd);
    if (alias < 0 || close(alias)) return 1;
    if (write(STDOUT_FILENO, "c", 1) != 1 || !receive(STDIN_FILENO, 'q')) return 1;
    return close(fd) != 0;
}

static int check_peer(int fd, const char *path, int ready, int control) {
    if (!receive(ready, 'l') || !expect_owner(fd, GUEST_BYTE, F_WRLCK, 0) ||
        !expect_owner(fd, OFD_BYTE, F_WRLCK, 1) || !conflicts(fd, F_SETLK, GUEST_BYTE) ||
        !conflicts(fd, F_SETLK, OFD_BYTE)) {
        fputs("native process did not observe both guest locks\n", stderr);
        return 1;
    }
    int other = open(path, O_RDONLY | O_CLOEXEC);
    if (other < 0 || close(other) || !expect_owner(fd, GUEST_BYTE, F_WRLCK, 0) ||
        !expect_owner(fd, OFD_BYTE, F_WRLCK, 1)) {
        fputs("native close affected a guest lock\n", stderr);
        return 1;
    }
    if (write(control, "c", 1) != 1 || !receive(ready, 'c') ||
        !expect_owner(fd, GUEST_BYTE, F_UNLCK, 0) || !expect_owner(fd, OFD_BYTE, F_WRLCK, 1)) {
        fputs("guest alias close did not release only the guest POSIX lock\n", stderr);
        return 1;
    }
    return write(control, "q", 1) != 1;
}

static int run_peer(const char *worker, const char *path, int fd) {
    char binary[4096];
    ssize_t length = readlink("/proc/self/exe", binary, sizeof(binary) - 1);
    if (length < 0) return 1;
    binary[length] = 0;
    int control[2], ready[2];
    if (pipe2(control, O_CLOEXEC) || pipe2(ready, O_CLOEXEC)) return 1;
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        if (dup2(control[0], STDIN_FILENO) < 0 || dup2(ready[1], STDOUT_FILENO) < 0) _exit(2);
        if (worker) execl(worker, worker, "run", "--root", "/", binary, "guest", path, (char *)NULL);
        else execl(binary, binary, "guest", path, (char *)NULL);
        perror("start POSIX lock peer");
        _exit(2);
    }
    close(control[0]);
    close(ready[1]);
    int failed = check_peer(fd, path, ready[0], control[1]);
    close(ready[0]);
    close(control[1]);
    if (failed) kill(child, SIGKILL);
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) return 1;
    if (failed || !expect_owner(fd, OFD_BYTE, F_UNLCK, 0)) return 1;
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "guest")) return guest(argv[2]);
    if (argc > 2) return 2;
    char path[] = "/tmp/vmia-host-lock-peer.XXXXXX";
    int fd = mkostemp(path, O_CLOEXEC);
    if (fd < 0) {
        perror("create host lock file");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    int failed = lock_byte(fd, F_SETLK, HOST_BYTE) || run_peer(argc == 2 ? argv[1] : NULL, path, fd);
    close(fd);
    unlink(path);
    if (failed) return 1;
    puts("native and guest POSIX and OFD locks contended on one inode");
    return 0;
}
