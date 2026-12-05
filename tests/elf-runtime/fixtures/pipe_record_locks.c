#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void require(int condition, const char *check) {
    if (!condition) {
        fprintf(stderr, "%s failed (errno %d)\n", check, errno);
        exit(1);
    }
}

static int lock_op(int fd, int command, short type, short whence) {
    struct flock range = {.l_type = type, .l_whence = whence, .l_len = 1};
    return fcntl(fd, command, &range);
}

static void expect_owner(int fd, short type, pid_t pid) {
    struct flock range = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    require(!fcntl(fd, F_GETLK, &range), "query record lock");
    require(range.l_type == type && (type == F_UNLCK || range.l_pid == pid), "record lock type and owner");
}

static void open_fifo(int fds[2]) {
    char directory[] = "/dev/shm/vmia-fifo-lock.XXXXXX";
    require(mkdtemp(directory) != NULL, "create fifo directory");
    char path[128];
    snprintf(path, sizeof(path), "%s/fifo", directory);
    require(!mkfifo(path, 0600), "create fifo");
    fds[0] = open(path, O_RDONLY | O_NONBLOCK);
    fds[1] = open(path, O_WRONLY | O_NONBLOCK);
    require(fds[0] >= 0 && fds[1] >= 0, "open fifo ends");
    require(!unlink(path) && !rmdir(directory), "remove fifo name");
}

static void check_posix(const int fds[2]) {
    require(!lock_op(fds[0], F_SETLK, F_RDLCK, SEEK_SET), "lock read end");
    pid_t pid = getpid();
    pid_t child = fork();
    require(child >= 0, "fork");
    if (!child) {
        // The child doesn't own the parent's lock even though it inherited these ends.
        require(!close(fds[0]), "child closes inherited end");
        expect_owner(fds[1], F_RDLCK, pid);
        int result = lock_op(fds[1], F_SETLK, F_WRLCK, SEEK_SET);
        require(result == -1 && (errno == EAGAIN || errno == EACCES), "write end conflicts with parent's read lock");
        _exit(0);
    }
    int status;
    require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0, "child lock checks");
    int alias = dup(fds[1]);
    require(alias >= 0 && !close(alias), "owner closes alias on other end");
    // Query as an OFD owner so the caller's own POSIX lock would also be visible.
    struct flock query = {.l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1};
    require(!fcntl(fds[1], F_OFD_GETLK, &query) && query.l_type == F_UNLCK, "close released POSIX lock");
}

static void queue_end(int socket, int fd) {
    char byte = 'x';
    struct iovec data = {.iov_base = &byte, .iov_len = 1};
    union { struct cmsghdr aligned; char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1,
                              .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(fd));
    memcpy(CMSG_DATA(header), &fd, sizeof(fd));
    require(sendmsg(socket, &message, 0) == 1, "queue end with SCM_RIGHTS");
}

static void check_ofd(const int fds[2]) {
    require(!lock_op(fds[0], F_OFD_SETLK, F_RDLCK, SEEK_CUR), "lock read description at current offset");
    int sockets[2];
    require(!socketpair(AF_UNIX, SOCK_STREAM, 0, sockets), "create rights queue");
    queue_end(sockets[0], fds[0]);
    require(!close(fds[0]), "close local read description");
    expect_owner(fds[1], F_RDLCK, -1);
    // Discard the unread message, dropping the last reference to the locked description.
    require(!close(sockets[1]) && !close(sockets[0]), "close rights queue");
    expect_owner(fds[1], F_UNLCK, 0);
}

int main(int argc, char **argv) {
    int fds[2];
    if (argc != 2) return 2;
    if (!strcmp(argv[1], "pipe")) require(!pipe(fds), "create pipe");
    else if (!strcmp(argv[1], "fifo")) open_fifo(fds);
    else return 2;
    check_posix(fds);
    check_ofd(fds);
    require(!close(fds[1]), "close write end");
    puts("pipe inode locks followed the POSIX owner and open description lifetime");
    return 0;
}
