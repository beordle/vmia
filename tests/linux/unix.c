// AF_UNIX sockets (runtime/refactor/14-unix-sockets.md), as a guest program sees them. Run by
// tests/linux/run.sh on the host kernel first and then under the worker with each engine, and by
// tools/wine_smoke.sh under the Windows worker:
//
//   unix all [DIRECTORY [SOCKETS]]
//              every check below; the host file sent in SCM_RIGHTS goes in a new directory of
//              DIRECTORY (/tmp by default), which every process must see (the Windows worker's
//              /tmp is a tmpfs of each process), and so do the pathname sockets, unless SOCKETS
//              names another directory for them: one where sockets can be made but that only
//              this process sees (the Windows worker's /tmp, since its host directories cannot
//              hold a socket node); the connection across fork then uses an abstract name.
//              Prints "check NAME" for each group that held, then PASSED or FAILED.
//   unix hold  a socketpair with bytes queued, then "holding" and 20 seconds of sleep: a snapshot
//              taken meanwhile is refused.
//   unix pingpong [ROUNDS [SIZE]]
//              a socketpair stream between two processes: the round-trip time of 1-byte
//              messages, then the throughput of SIZE-byte writes, as "latency N ns" and
//              "throughput N MB/s".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(condition)                                                                           \
    do {                                                                                           \
        if (!(condition)) {                                                                        \
            printf("FAIL %s:%d: %s (errno %d)\n", __FILE__, __LINE__, #condition, errno);          \
            fflush(stdout);                                                                        \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

static char directory[200];
static char sockets[200]; // where pathname sockets go
static int sockets_shared = 1; // whether a fork child sees `sockets`

static void passed(const char *name, int before) {
    if (failures == before) printf("check %s\n", name);
}

static socklen_t path_address(struct sockaddr_un *address, const char *name) {
    memset(address, 0, sizeof(*address));
    address->sun_family = AF_UNIX;
    snprintf(address->sun_path, sizeof(address->sun_path), "%s/%s", sockets, name);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(address->sun_path) + 1);
}

static socklen_t abstract_address(struct sockaddr_un *address, const char *name) {
    memset(address, 0, sizeof(*address));
    address->sun_family = AF_UNIX;
    size_t length = strlen(name);
    memcpy(address->sun_path + 1, name, length);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + length);
}

static int64_t now_ns(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (int64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

static void wait_child(pid_t pid, int expected) {
    int status = -1;
    CHECK(waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == expected);
}

// ---- Stream ---------------------------------------------------------------------------------------

static volatile sig_atomic_t sigpipes;
static void on_sigpipe(int signal) {
    (void)signal;
    ++sigpipes;
}

static void check_stream(void) {
    int before = failures;
    int pair[2];
    char buffer[64];
    struct sigaction action = {.sa_handler = on_sigpipe}, previous;
    sigaction(SIGPIPE, &action, &previous);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    // Writes merge into one byte stream.
    CHECK(write(pair[0], "abc", 3) == 3);
    CHECK(write(pair[0], "def", 3) == 3);
    CHECK(read(pair[1], buffer, sizeof(buffer)) == 6 && !memcmp(buffer, "abcdef", 6));
    int type = 0;
    socklen_t length = sizeof(type);
    CHECK(getsockopt(pair[0], SOL_SOCKET, SO_TYPE, &type, &length) == 0 && type == SOCK_STREAM);
    struct stat status;
    CHECK(fstat(pair[0], &status) == 0 && S_ISSOCK(status.st_mode));
    // FIONREAD and MSG_PEEK see what is queued without taking it.
    CHECK(send(pair[1], "xyz", 3, 0) == 3);
    int queued = 0;
    CHECK(ioctl(pair[0], FIONREAD, &queued) == 0 && queued == 3);
    CHECK(recv(pair[0], buffer, 2, MSG_PEEK) == 2 && !memcmp(buffer, "xy", 2));
    CHECK(recv(pair[0], buffer, sizeof(buffer), 0) == 3 && !memcmp(buffer, "xyz", 3));
    // Nothing queued: EAGAIN without waiting.
    CHECK(recv(pair[0], buffer, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    // Half-close: the peer reads the end, and can still write back.
    CHECK(shutdown(pair[0], SHUT_WR) == 0);
    CHECK(read(pair[1], buffer, 1) == 0);
    CHECK(write(pair[1], "back", 4) == 4);
    CHECK(read(pair[0], buffer, sizeof(buffer)) == 4);
    sigpipes = 0;
    CHECK(write(pair[0], "x", 1) == -1 && errno == EPIPE);
    CHECK(sigpipes == 1);
    close(pair[0]);
    close(pair[1]);

    // A full buffer: EAGAIN when non-blocking.
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) == 0);
    int size = 4096;
    CHECK(setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == 0);
    length = sizeof(size);
    CHECK(getsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &size, &length) == 0 && size == 8192);
    static char block[65536];
    ssize_t total = 0, written;
    while ((written = write(pair[0], block, sizeof(block))) > 0) total += written;
    CHECK(written == -1 && errno == EAGAIN);
    CHECK(total > 0 && total < 65536 * 4);
    struct pollfd watch = {.fd = pair[0], .events = POLLOUT};
    CHECK(poll(&watch, 1, 0) == 0);
    close(pair[0]);
    close(pair[1]);
    // Closing with unread data: the peer's next read is ECONNRESET, then the end.
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    CHECK(write(pair[1], "unread", 6) == 6);
    close(pair[0]);
    CHECK(read(pair[1], buffer, sizeof(buffer)) == -1 && errno == ECONNRESET);
    CHECK(read(pair[1], buffer, sizeof(buffer)) == 0);
    // Writing to a closed peer: EPIPE and SIGPIPE, but no signal with MSG_NOSIGNAL.
    sigpipes = 0;
    CHECK(write(pair[1], "x", 1) == -1 && errno == EPIPE);
    CHECK(sigpipes == 1);
    CHECK(send(pair[1], "x", 1, MSG_NOSIGNAL) == -1 && errno == EPIPE);
    CHECK(sigpipes == 1);
    sigaction(SIGPIPE, &previous, NULL);
    close(pair[1]);
    passed("stream", before);
}

// ---- Seqpacket and datagrams ------------------------------------------------------------------------

static void check_seqpacket(void) {
    int before = failures;
    int pair[2];
    char buffer[64];
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    CHECK(write(pair[0], "first", 5) == 5);
    CHECK(write(pair[0], "second", 6) == 6);
    CHECK(write(pair[0], "", 0) == 0);
    // Records keep their bounds; a short buffer truncates one, MSG_TRUNC giving its real length.
    CHECK(read(pair[1], buffer, sizeof(buffer)) == 5);
    struct iovec vector = {buffer, 3};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1};
    CHECK(recvmsg(pair[1], &message, 0) == 3 && (message.msg_flags & MSG_TRUNC));
    CHECK(recv(pair[1], buffer, sizeof(buffer), MSG_DONTWAIT) == 0); // the empty record
    CHECK(send(pair[0], "long record", 11, 0) == 11);
    CHECK(recv(pair[1], buffer, 2, MSG_TRUNC) == 11);
    close(pair[0]);
    CHECK(read(pair[1], buffer, sizeof(buffer)) == 0);
    close(pair[1]);
    passed("seqpacket", before);
}

static void check_datagram(void) {
    int before = failures;
    int pair[2];
    char buffer[64];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
    CHECK(send(pair[0], "one", 3, 0) == 3);
    CHECK(send(pair[0], "two!", 4, 0) == 4);
    CHECK(recv(pair[1], buffer, sizeof(buffer), 0) == 3);
    CHECK(recv(pair[1], buffer, 2, 0) == 2);
    CHECK(recv(pair[1], buffer, sizeof(buffer), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    // Larger than the send buffer: EMSGSIZE.
    static char big[300000];
    CHECK(send(pair[0], big, sizeof(big), 0) == -1 && errno == EMSGSIZE);
    close(pair[0]);
    close(pair[1]);

    // A bound receiver and unbound senders, by sendto.
    struct sockaddr_un address, from;
    socklen_t length = abstract_address(&address, "vmia-unix-dgram");
    int server = socket(AF_UNIX, SOCK_DGRAM, 0), client = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(server >= 0 && client >= 0);
    CHECK(bind(server, (struct sockaddr *)&address, length) == 0);
    CHECK(sendto(client, "hello", 5, 0, (struct sockaddr *)&address, length) == 5);
    socklen_t from_length = sizeof(from);
    CHECK(recvfrom(server, buffer, sizeof(buffer), 0, (struct sockaddr *)&from, &from_length) == 5);
    CHECK(from_length == 0); // an unnamed sender
    // A named one is seen by its name.
    struct sockaddr_un client_address;
    socklen_t client_length = abstract_address(&client_address, "vmia-unix-dgram-client");
    CHECK(bind(client, (struct sockaddr *)&client_address, client_length) == 0);
    CHECK(sendto(client, "named", 5, 0, (struct sockaddr *)&address, length) == 5);
    from_length = sizeof(from);
    CHECK(recvfrom(server, buffer, sizeof(buffer), 0, (struct sockaddr *)&from, &from_length) == 5);
    CHECK(from_length == client_length && !memcmp(&from, &client_address, client_length));
    // Connected: send without an address; a name nobody has is ECONNREFUSED.
    CHECK(connect(client, (struct sockaddr *)&address, length) == 0);
    CHECK(send(client, "c", 1, 0) == 1);
    CHECK(recv(server, buffer, sizeof(buffer), 0) == 1);
    struct sockaddr_un nobody;
    socklen_t nobody_length = abstract_address(&nobody, "vmia-unix-nobody");
    CHECK(sendto(client, "x", 1, 0, (struct sockaddr *)&nobody, nobody_length) == -1 && errno == ECONNREFUSED);
    close(server);
    // Its peer gone: ECONNREFUSED on the next send.
    CHECK(send(client, "c", 1, 0) == -1 && errno == ECONNREFUSED);
    close(client);
    passed("dgram", before);
}

// ---- Names ------------------------------------------------------------------------------------------

static void check_names(void) {
    int before = failures;
    struct sockaddr_un address, seen;
    socklen_t length = path_address(&address, "listener");
    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(bind(server, (struct sockaddr *)&address, length) == 0);
    struct stat status;
    CHECK(stat(address.sun_path, &status) == 0 && S_ISSOCK(status.st_mode));
    socklen_t seen_length = sizeof(seen);
    CHECK(getsockname(server, (struct sockaddr *)&seen, &seen_length) == 0 && seen_length == length &&
          !strcmp(seen.sun_path, address.sun_path));
    // The name is taken while the node is there; bound once.
    int other = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(bind(other, (struct sockaddr *)&address, length) == -1 && errno == EADDRINUSE);
    struct sockaddr_un second;
    socklen_t second_length = path_address(&second, "second");
    CHECK(bind(server, (struct sockaddr *)&second, second_length) == -1 && errno == EINVAL);
    CHECK(access(second.sun_path, F_OK) == -1 && errno == ENOENT); // and no node is left
    // Not listening yet: refused.
    CHECK(connect(other, (struct sockaddr *)&address, length) == -1 && errno == ECONNREFUSED);
    CHECK(listen(server, 4) == 0);
    int accepting = 0;
    socklen_t option_length = sizeof(accepting);
    CHECK(getsockopt(server, SOL_SOCKET, SO_ACCEPTCONN, &accepting, &option_length) == 0 && accepting == 1);
    CHECK(connect(other, (struct sockaddr *)&address, length) == 0);
    seen_length = sizeof(seen);
    CHECK(getpeername(other, (struct sockaddr *)&seen, &seen_length) == 0 && !strcmp(seen.sun_path, address.sun_path));
    seen_length = sizeof(seen);
    int accepted = accept4(server, (struct sockaddr *)&seen, &seen_length, SOCK_CLOEXEC);
    CHECK(accepted >= 0 && seen_length == sizeof(sa_family_t)); // the client has no name
    CHECK(accepted < 0 || (fcntl(accepted, F_GETFD) & FD_CLOEXEC));
    seen_length = sizeof(seen);
    CHECK(getsockname(accepted, (struct sockaddr *)&seen, &seen_length) == 0 && !strcmp(seen.sun_path, address.sun_path));
    close(accepted);
    close(other);
    close(server);
    // The node stays after the socket; unlinked, the name is free again.
    CHECK(stat(address.sun_path, &status) == 0);
    other = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(connect(other, (struct sockaddr *)&address, length) == -1 && errno == ECONNREFUSED);
    CHECK(unlink(address.sun_path) == 0);
    CHECK(connect(other, (struct sockaddr *)&address, length) == -1 && errno == ENOENT);
    // A file that is no socket.
    struct sockaddr_un file_address;
    socklen_t file_length = path_address(&file_address, "plain");
    close(open(file_address.sun_path, O_CREAT | O_WRONLY, 0644));
    CHECK(connect(other, (struct sockaddr *)&file_address, file_length) == -1 && errno == ECONNREFUSED);
    unlink(file_address.sun_path);
    close(other);

    // Abstract names: no node, freed with the socket.
    length = abstract_address(&address, "vmia-unix-abstract");
    server = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    CHECK(bind(server, (struct sockaddr *)&address, length) == 0);
    other = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    CHECK(bind(other, (struct sockaddr *)&address, length) == -1 && errno == EADDRINUSE);
    seen_length = sizeof(seen);
    CHECK(getsockname(server, (struct sockaddr *)&seen, &seen_length) == 0 && seen_length == length &&
          !memcmp(&seen, &address, length));
    close(server);
    CHECK(bind(other, (struct sockaddr *)&address, length) == 0);
    close(other);

    // Autobind: the family alone gives an abstract name of five hex digits.
    server = socket(AF_UNIX, SOCK_DGRAM, 0);
    struct sockaddr_un family_only = {.sun_family = AF_UNIX};
    CHECK(bind(server, (struct sockaddr *)&family_only, sizeof(sa_family_t)) == 0);
    seen_length = sizeof(seen);
    CHECK(getsockname(server, (struct sockaddr *)&seen, &seen_length) == 0 &&
          seen_length == offsetof(struct sockaddr_un, sun_path) + 6 && seen.sun_path[0] == 0);
    close(server);
    // An unbound socket's name is the family alone.
    server = socket(AF_UNIX, SOCK_STREAM, 0);
    seen_length = sizeof(seen);
    CHECK(getsockname(server, (struct sockaddr *)&seen, &seen_length) == 0 && seen_length == sizeof(sa_family_t));
    CHECK(getpeername(server, (struct sockaddr *)&seen, &seen_length) == -1 && errno == ENOTCONN);
    close(server);
    passed("names", before);
}

// ---- Across processes -------------------------------------------------------------------------------

// connect and accept across fork, SO_PEERCRED on both ends, and wakeups of poll and epoll.
static void check_fork(void) {
    int before = failures;
    struct sockaddr_un address;
    socklen_t length = sockets_shared ? path_address(&address, "forked") : abstract_address(&address, "vmia-unix-forked");
    if (sockets_shared) unlink(address.sun_path);
    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(bind(server, (struct sockaddr *)&address, length) == 0 && listen(server, 1) == 0);
    pid_t child = fork();
    if (!child) {
        int client = socket(AF_UNIX, SOCK_STREAM, 0);
        int ok = connect(client, (struct sockaddr *)&address, length) == 0;
        struct ucred peer;
        socklen_t peer_length = sizeof(peer);
        ok = ok && getsockopt(client, SOL_SOCKET, SO_PEERCRED, &peer, &peer_length) == 0 && peer.pid == getppid();
        usleep(100000); // the parent sleeps in poll by now
        ok = ok && write(client, "p", 1) == 1;
        usleep(100000); // and now in epoll_wait
        ok = ok && write(client, "e", 1) == 1;
        char byte;
        ok = ok && read(client, &byte, 1) == 1 && byte == 'r'; // the parent's answer wakes this one
        _exit(ok ? 0 : 1);
    }
    int accepted = accept(server, NULL, NULL);
    CHECK(accepted >= 0);
    struct ucred peer;
    socklen_t peer_length = sizeof(peer);
    CHECK(getsockopt(accepted, SOL_SOCKET, SO_PEERCRED, &peer, &peer_length) == 0 && peer.pid == child &&
          peer.uid == getuid() && peer.gid == getgid());
    struct pollfd watch = {.fd = accepted, .events = POLLIN};
    int64_t start = now_ns();
    CHECK(poll(&watch, 1, 5000) == 1 && (watch.revents & POLLIN));
    CHECK(now_ns() - start < 4000000000);
    char byte;
    CHECK(read(accepted, &byte, 1) == 1 && byte == 'p');
    int epoll = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN, .data.fd = accepted}, ready;
    CHECK(epoll_ctl(epoll, EPOLL_CTL_ADD, accepted, &event) == 0);
    CHECK(epoll_wait(epoll, &ready, 1, 5000) == 1 && ready.data.fd == accepted);
    CHECK(read(accepted, &byte, 1) == 1 && byte == 'e');
    CHECK(write(accepted, "r", 1) == 1);
    wait_child(child, 0);
    // The child is gone: the end of the stream, and poll says so.
    watch.revents = 0;
    CHECK(poll(&watch, 1, 1000) == 1 && (watch.revents & (POLLIN | POLLHUP)));
    CHECK(read(accepted, &byte, 1) == 0);
    close(epoll);
    close(accepted);
    close(server);
    if (sockets_shared) unlink(address.sun_path);
    passed("fork", before);
}

// ---- Files in flight ------------------------------------------------------------------------------

static int send_fds(int socket, const int *fds, int count, const char *data) {
    char control[CMSG_SPACE(sizeof(int) * 8)] = {0};
    struct iovec vector = {(void *)data, strlen(data)};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control,
                             .msg_controllen = CMSG_SPACE(sizeof(int) * count)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int) * count);
    memcpy(CMSG_DATA(header), fds, sizeof(int) * count);
    return (int)sendmsg(socket, &message, 0);
}

// Receives up to `room` descriptors into fds; returns their count, or -1. *flags gets msg_flags.
static int receive_fds(int socket, int *fds, int room, int receive_flags, int *flags, char *data, size_t size) {
    char control[CMSG_SPACE(sizeof(int) * 8)] = {0};
    struct iovec vector = {data, size};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control,
                             .msg_controllen = room ? CMSG_LEN(sizeof(int) * room) : 0};
    ssize_t received = recvmsg(socket, &message, receive_flags);
    if (received < 0) return -1;
    if (flags) *flags = message.msg_flags;
    int count = 0;
    for (struct cmsghdr *header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS) continue;
        int more = (int)((header->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        memcpy(fds + count, CMSG_DATA(header), sizeof(int) * more);
        count += more;
    }
    return count;
}

// A host file, a socket, a pipe and a directory go to another process, whose sender ends before
// it receives. The directory is the same directory there: fchdir enters it, and names resolve in it
// (Wine's server hands its clients directory descriptors so).
static void check_rights(void) {
    int before = failures;
    int channel[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, channel) == 0);
    char path[256];
    snprintf(path, sizeof(path), "%s/sent-file", directory);
    pid_t child = fork();
    if (!child) {
        close(channel[1]);
        int ok = 1;
        int file = open(path, O_CREAT | O_RDWR | O_TRUNC, 0644);
        ok = ok && file >= 0 && write(file, "file contents", 13) == 13 && lseek(file, 5, SEEK_SET) == 5;
        int pair[2], pipe_ends[2];
        ok = ok && socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 && pipe(pipe_ends) == 0;
        ok = ok && write(pair[1], "via socket", 10) == 10 && write(pipe_ends[1], "via pipe", 8) == 8;
        int folder = open(directory, O_RDONLY | O_DIRECTORY);
        int fds[4] = {file, pair[0], pipe_ends[0], folder};
        ok = ok && folder >= 0 && send_fds(channel[0], fds, 4, "R") == 1;
        _exit(ok ? 0 : 1); // closes every descriptor: the ones in flight stay open
    }
    close(channel[0]);
    wait_child(child, 0);
    int fds[8] = {-1, -1, -1, -1};
    char data[16];
    int flags = 0;
    CHECK(receive_fds(channel[1], fds, 4, MSG_CMSG_CLOEXEC, &flags, data, sizeof(data)) == 4);
    CHECK(!(flags & MSG_CTRUNC));
    CHECK(fds[0] >= 0 && (fcntl(fds[0], F_GETFD) & FD_CLOEXEC));
    char buffer[32] = {0};
    // The same open file: its offset came along.
    CHECK(read(fds[0], buffer, sizeof(buffer)) == 8 && !memcmp(buffer, "contents", 8));
    CHECK(read(fds[1], buffer, sizeof(buffer)) == 10 && !memcmp(buffer, "via socket", 10));
    CHECK(read(fds[2], buffer, sizeof(buffer)) == 8 && !memcmp(buffer, "via pipe", 8));
    // The socket's other end went with the sender: the end of its stream.
    CHECK(read(fds[1], buffer, sizeof(buffer)) == 0);
    // The directory: a name in it, then the working directory, as its path.
    char cwd[512], here[512], real[512];
    int named = openat(fds[3], "sent-file", O_RDONLY);
    CHECK(named >= 0 && read(named, buffer, 4) == 4 && !memcmp(buffer, "file", 4));
    if (named >= 0) close(named);
    CHECK(getcwd(here, sizeof(here)) != NULL);
    CHECK(fchdir(fds[3]) == 0 && getcwd(cwd, sizeof(cwd)) && realpath(directory, real) && !strcmp(cwd, real));
    CHECK(chdir(here) == 0);
    for (int index = 0; index < 4; ++index) close(fds[index]);
    unlink(path);

    // Room for one of three: MSG_CTRUNC, and the rest are closed. MSG_PEEK installs copies and
    // leaves them queued.
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
    int three[3] = {pair[0], pair[1], channel[1]};
    int local[2];
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, local) == 0);
    CHECK(send_fds(local[0], three, 3, "T") == 1);
    CHECK(receive_fds(local[1], fds, 3, MSG_PEEK, &flags, data, sizeof(data)) == 3);
    for (int index = 0; index < 3; ++index) close(fds[index]);
    CHECK(receive_fds(local[1], fds, 1, 0, &flags, data, sizeof(data)) == 1 && (flags & MSG_CTRUNC));
    struct stat status;
    CHECK(fstat(fds[0], &status) == 0 && S_ISSOCK(status.st_mode));
    close(fds[0]);
    // No control buffer at all: every descriptor goes, MSG_CTRUNC tells.
    CHECK(send_fds(local[0], three, 2, "U") == 1);
    CHECK(receive_fds(local[1], fds, 0, 0, &flags, data, sizeof(data)) == 0 && (flags & MSG_CTRUNC));
    // A descriptor that is not one: EBADF, nothing sent.
    int bad = 999;
    CHECK(send_fds(local[0], &bad, 1, "B") == -1 && errno == EBADF);
    CHECK(recv(local[1], data, sizeof(data), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    close(local[0]);
    close(local[1]);
    close(pair[0]);
    close(pair[1]);
    close(channel[1]);
    passed("rights", before);
}

// A socket in flight in its own queue is a cycle that only the collector closes: the peer sees the
// end once the last descriptor is gone.
static void check_cycle(void) {
    int before = failures;
    int pair[2], watch[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, watch) == 0);
    // pair[1] carries itself and watch[0]; only watch[1] stays out.
    int fds[2] = {pair[1], watch[0]};
    CHECK(send_fds(pair[0], fds, 2, "C") == 1);
    close(watch[0]);
    close(pair[0]);
    close(pair[1]);
    // Ours collects at the close; Linux's collector runs later, from a work queue that a later
    // send of files may start: such sends nudge it while the end has not come.
    char byte;
    struct pollfd poll_watch = {.fd = watch[1], .events = POLLIN};
    int ready = 0;
    for (int tries = 0; tries < 50 && !(ready = poll(&poll_watch, 1, 100)); ++tries) {
        int nudge[2], received;
        if (socketpair(AF_UNIX, SOCK_DGRAM, 0, nudge)) break;
        int sent = nudge[1];
        if (send_fds(nudge[0], &sent, 1, "n") == 1 && receive_fds(nudge[1], &received, 1, 0, &(int){0}, &(char){0}, 1) == 1)
            close(received);
        close(nudge[0]);
        close(nudge[1]);
    }
    CHECK(ready == 1);
    CHECK(read(watch[1], &byte, 1) == 0);
    close(watch[1]);
    passed("cycle", before);
}

// SO_PASSCRED: the receiver gets the sender's credentials with every message.
static void check_credentials(void) {
    int before = failures;
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0);
    struct ucred peer;
    socklen_t peer_length = sizeof(peer);
    CHECK(getsockopt(pair[0], SOL_SOCKET, SO_PEERCRED, &peer, &peer_length) == 0 && peer.pid == getpid());
    int on = 1;
    CHECK(setsockopt(pair[1], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) == 0);
    pid_t child = fork();
    if (!child) _exit(send(pair[0], "c", 1, 0) == 1 ? 0 : 1);
    wait_child(child, 0);
    char data[4], control[CMSG_SPACE(sizeof(struct ucred))];
    struct iovec vector = {data, sizeof(data)};
    struct msghdr message = {.msg_iov = &vector, .msg_iovlen = 1, .msg_control = control,
                             .msg_controllen = sizeof(control)};
    CHECK(recvmsg(pair[1], &message, 0) == 1);
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    CHECK(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_CREDENTIALS);
    if (header) {
        struct ucred credentials;
        memcpy(&credentials, CMSG_DATA(header), sizeof(credentials));
        CHECK(credentials.pid == child && credentials.uid == getuid() && credentials.gid == getgid());
    }
    // Without SO_PASSCRED, nothing.
    on = 0;
    CHECK(setsockopt(pair[1], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) == 0);
    CHECK(send(pair[0], "d", 1, 0) == 1);
    message.msg_controllen = sizeof(control);
    CHECK(recvmsg(pair[1], &message, 0) == 1 && message.msg_controllen == 0);
    // As root: a child with real uid 1000 and effective uid 2000 (gid 100). A message carries the
    // real ids, or those the sender gives when it may claim them; SO_PEERCRED the effective ones.
    if (getuid() == 0) {
        on = 1;
        CHECK(setsockopt(pair[1], SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) == 0);
        child = fork();
        if (!child) {
            int ok = setgid(100) == 0 && setresuid(1000, 2000, 1000) == 0;
            struct ucred claim = {.pid = getpid(), .uid = 0, .gid = 100};
            char out_control[CMSG_SPACE(sizeof(claim))];
            struct iovec out_vector = {"g", 1};
            struct msghdr out = {.msg_iov = &out_vector, .msg_iovlen = 1, .msg_control = out_control,
                                 .msg_controllen = sizeof(out_control)};
            struct cmsghdr *claimed = CMSG_FIRSTHDR(&out);
            claimed->cmsg_level = SOL_SOCKET;
            claimed->cmsg_type = SCM_CREDENTIALS;
            claimed->cmsg_len = CMSG_LEN(sizeof(claim));
            memcpy(CMSG_DATA(claimed), &claim, sizeof(claim));
            ok = ok && sendmsg(pair[0], &out, 0) == -1 && errno == EPERM; // uid 0 is none of its own
            claim.uid = 2000;
            memcpy(CMSG_DATA(claimed), &claim, sizeof(claim));
            ok = ok && sendmsg(pair[0], &out, 0) == 1;
            ok = ok && send(pair[0], "r", 1, 0) == 1;
            int own[2];
            struct ucred seen;
            socklen_t seen_length = sizeof(seen);
            ok = ok && socketpair(AF_UNIX, SOCK_STREAM, 0, own) == 0 &&
                 getsockopt(own[0], SOL_SOCKET, SO_PEERCRED, &seen, &seen_length) == 0 && seen.uid == 2000 &&
                 seen.gid == 100;
            _exit(ok ? 0 : 1);
        }
        wait_child(child, 0);
        for (int index = 0; index < 2; ++index) {
            message.msg_controllen = sizeof(control);
            CHECK(recvmsg(pair[1], &message, 0) == 1);
            header = CMSG_FIRSTHDR(&message);
            CHECK(header && header->cmsg_type == SCM_CREDENTIALS);
            if (header) {
                struct ucred credentials;
                memcpy(&credentials, CMSG_DATA(header), sizeof(credentials));
                CHECK(credentials.pid == child && credentials.uid == (index ? 1000u : 2000u) && credentials.gid == 100);
            }
        }
    }
    close(pair[0]);
    close(pair[1]);
    passed("credentials", before);
}

// A blocked sender is woken by a reader in another process; a blocked reader by a writer.
static void check_blocking(void) {
    int before = failures;
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    enum { TOTAL = 4 * 1024 * 1024 };
    pid_t child = fork();
    if (!child) {
        close(pair[0]);
        static char block[65536];
        size_t total = 0;
        ssize_t got;
        while ((got = read(pair[1], block, sizeof(block))) > 0) total += (size_t)got;
        _exit(total == TOTAL ? 0 : 1);
    }
    close(pair[1]);
    static char block[256 * 1024];
    size_t sent = 0;
    while (sent < TOTAL) {
        ssize_t written = write(pair[0], block, sizeof(block));
        if (written <= 0) break;
        sent += (size_t)written;
    }
    CHECK(sent == TOTAL);
    close(pair[0]);
    wait_child(child, 0);
    // SO_RCVTIMEO ends a wait with EAGAIN.
    CHECK(socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) == 0);
    struct timeval timeout = {0, 100000};
    CHECK(setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    char byte;
    int64_t start = now_ns();
    CHECK(recv(pair[0], &byte, 1, 0) == -1 && errno == EAGAIN);
    CHECK(now_ns() - start >= 90000000);
    close(pair[0]);
    close(pair[1]);
    passed("blocking", before);
}

// ---- Ping-pong --------------------------------------------------------------------------------------

static int pingpong(int rounds, size_t size) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return 1;
    char *buffer = calloc(1, size);
    pid_t child = fork();
    if (!child) {
        close(pair[0]);
        char byte;
        for (int round = 0; round < rounds; ++round)
            if (read(pair[1], &byte, 1) != 1 || write(pair[1], &byte, 1) != 1) _exit(1);
        size_t total = 0;
        ssize_t got;
        while ((got = read(pair[1], buffer, size)) > 0) total += (size_t)got;
        _exit(write(pair[1], "d", 1) == 1 ? 0 : 1);
    }
    close(pair[1]);
    char byte = 'x';
    int64_t start = now_ns();
    for (int round = 0; round < rounds; ++round)
        if (write(pair[0], &byte, 1) != 1 || read(pair[0], &byte, 1) != 1) return 1;
    int64_t latency = (now_ns() - start) / rounds;
    size_t bytes = (size_t)256 * 1024 * 1024;
    start = now_ns();
    for (size_t sent = 0; sent < bytes;) {
        ssize_t written = write(pair[0], buffer, size);
        if (written <= 0) return 1;
        sent += (size_t)written;
    }
    shutdown(pair[0], SHUT_WR);
    if (read(pair[0], &byte, 1) != 1) return 1;
    int64_t elapsed = now_ns() - start;
    printf("latency %lld ns\n", (long long)latency);
    printf("throughput %lld MB/s\n", (long long)((double)bytes / 1e6 / ((double)elapsed / 1e9)));
    int status;
    waitpid(child, &status, 0);
    return WIFEXITED(status) && !WEXITSTATUS(status) ? 0 : 1;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc >= 2 && !strcmp(argv[1], "pingpong"))
        return pingpong(argc > 2 ? atoi(argv[2]) : 20000, argc > 3 ? (size_t)atol(argv[3]) : 65536);
    if (argc == 2 && !strcmp(argv[1], "hold")) {
        // Bytes queued in a pair across a snapshot: the restored process reads them.
        int pair[2];
        char got[8] = {0};
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) || write(pair[0], "queued", 6) != 6) return 1;
        printf("holding\n");
        fflush(stdout);
        sleep(3);
        if (read(pair[1], got, sizeof(got)) != 6 || memcmp(got, "queued", 6)) {
            printf("queued bytes lost\n");
            return 1;
        }
        printf("queued kept\n");
        return 0;
    }
    if (argc < 2 || argc > 4 || strcmp(argv[1], "all")) {
        fprintf(stderr, "usage: unix all [DIRECTORY [SOCKETS]] | unix hold | unix pingpong [ROUNDS [SIZE]]\n");
        return 2;
    }
    snprintf(directory, sizeof(directory), "%s/unix-test-XXXXXX", argc >= 3 ? argv[2] : "/tmp");
    if (!mkdtemp(directory)) {
        perror("mkdtemp");
        return 2;
    }
    strcpy(sockets, directory);
    if (argc == 4) {
        snprintf(sockets, sizeof(sockets), "%s/unix-sockets-XXXXXX", argv[3]);
        if (!mkdtemp(sockets)) {
            perror("mkdtemp");
            return 2;
        }
        sockets_shared = 0;
    }
    check_stream();
    check_seqpacket();
    check_datagram();
    check_names();
    check_fork();
    check_rights();
    check_cycle();
    check_credentials();
    check_blocking();
    rmdir(directory);
    if (!sockets_shared) rmdir(sockets);
    printf("%s\n", failures ? "FAILED" : "PASSED");
    return failures ? 1 : 0;
}
