#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/uio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sendfile.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s (errno %d)\n", __LINE__, #x, errno); return 1; } } while (0)
#define XT "/proc/net/xt_qtaguid/"

static int command(const char *fmt, int fd) {
    char buf[80];
    int n = snprintf(buf, sizeof(buf), fmt, fd);
    int ctrl = open(XT "ctrl", O_WRONLY);
    if (ctrl < 0) return -1;
    int rc = write(ctrl, buf, n);
    close(ctrl);
    return rc == n ? 0 : -1;
}

static int counts(unsigned uid, unsigned long long tag, int set, int rx, int tx) {
    FILE *f = fopen(XT "stats", "r");
    if (!f) return 0;
    char line[512], name[16];
    int matches = 0, idx = 1;
    if (!fgets(line, sizeof(line), f)) { fclose(f); return 0; }
    while (fgets(line, sizeof(line), f)) {
        int i, s, r, t, rp, tp;
        unsigned user;
        unsigned long long key;
        if (sscanf(line, "%d %15s %llx %u %d %d %d %d %d", &i, name, &key, &user, &s, &r, &rp, &t, &tp) != 9 ||
            i != ++idx) { fclose(f); return 0; }
        if (!strcmp(name, "lo") && user == uid && key == tag && s == set && r == rx && t == tx) matches++;
    }
    fclose(f);
    return matches == 1;
}

static int gateway(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = inet_addr("10.0.2.2")};
    CHECK(fd >= 0 && !connect(fd, (void *)&address, sizeof(address)));
    struct iovec vectors[] = {{"guest-", 6}, {"data", 4}};
    CHECK(writev(fd, vectors, 2) == 10);
    char buf[8];
    CHECK(recv(fd, buf, 1, MSG_PEEK) == 1);
    CHECK(recv(fd, buf, sizeof(buf), MSG_WAITALL) == 8 && !memcmp(buf, "vmia-ack", 8));
    close(fd);
    FILE *f = fopen(XT "iface_stat_all", "r");
    CHECK(f);
    char line[256];
    int rx, tx;
    CHECK(fgets(line, sizeof(line), f) && fgets(line, sizeof(line), f));
    CHECK(sscanf(line, "eth0 1 0 0 0 0 %d %*d %d", &rx, &tx) == 2 && rx == 8 && tx == 10);
    fclose(f);
    return 0;
}

static int has_mark(int fd, unsigned expected) {
    unsigned value;
    socklen_t size = sizeof(value);
    return !getsockopt(fd, SOL_SOCKET, SO_MARK, &value, &size) && size == sizeof(value) && value == expected;
}

// The client creates its socket after fork. Only SCM_RIGHTS lets the other process
// mark that open description, just as a network service does for its clients.
static int mark_via_rights(void) {
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    char byte = 'm';
    struct iovec io = {&byte, 1};
    _Alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {0};
    struct msghdr msg = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    unsigned mark = 0x1234abcd;
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(pair[0]);
        CHECK(recvmsg(pair[1], &msg, 0) == 1);
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        CHECK(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && c->cmsg_len == CMSG_LEN(sizeof(int)));
        int fd;
        memcpy(&fd, CMSG_DATA(c), sizeof(fd));
        CHECK(has_mark(fd, 0));
        CHECK(!setsockopt(fd, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)));
        close(fd);
        _exit(0);
    }
    close(pair[1]);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(fd));
    memcpy(CMSG_DATA(c), &fd, sizeof(fd));
    CHECK(sendmsg(pair[0], &msg, 0) == 1);
    close(pair[0]);
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    if (status) fprintf(stderr, "SCM_RIGHTS child status %d\n", status);
    CHECK(!status);
    CHECK(has_mark(fd, mark));
    close(fd);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "capacity")) {
        for (int uid = 0; uid < 2048; uid++) CHECK(!command("s 1 %d", uid));
        CHECK(command("s 1 %d", 2048) < 0 && errno == ENOSPC);
        CHECK(!command("d 0 %d", 1));
        CHECK(!command("s 1 %d", 2048));
        return 0;
    }
    if (argc == 2) return gateway(atoi(argv[1]));
    CHECK(!mark_via_rights());
    int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    CHECK(a >= 0 && b >= 0 && bind(b, (void *)&addr, len) == 0);
    unsigned mark = 0xf0a51234;
    CHECK(has_mark(a, 0) && has_mark(b, 0));
    CHECK(setsockopt(a, SOL_SOCKET, SO_MARK, &mark, 2) < 0 && errno == EINVAL);
    int alias = dup(a);
    CHECK(alias >= 0 && !setsockopt(alias, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)));
    close(alias);
    CHECK(has_mark(a, mark) && has_mark(b, 0));
    CHECK(!getsockname(b, (void *)&addr, &len) && !connect(a, (void *)&addr, len));
    int copy = dup(a);
    CHECK(copy >= 0);
    CHECK(command("t %d 1 42", copy) == -1);
    CHECK(!command("t %d 4294967296 42", copy));
    CHECK(!command("s 1 %d", 42));
    close(copy);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) _exit(write(a, "hello", 5) == 5 ? 0 : 1);
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    char buf[16];
    CHECK(recv(b, buf, sizeof(buf), MSG_PEEK) == 5);
    CHECK(counts(42, 1ULL << 32, 1, 0, 5));
    CHECK(counts(42, 0, 1, 0, 5));
    CHECK(recv(b, buf, 2, 0) == 2);
    CHECK(counts(geteuid(), 0, 0, 5, 0));
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!setgroups(0, NULL) && !setuid(12345));
        CHECK(has_mark(a, mark));
        CHECK(setsockopt(a, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)) < 0 && errno == EPERM);
        CHECK(!counts(42, 0, 1, 0, 5));
        CHECK(command("t %d 0 42", a) < 0 && errno == EPERM);
        CHECK(command("s 0 %d", 42) < 0 && errno == EPERM);
        _exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    CHECK(!command("u %d", a));
    CHECK(send(a, "!", 1, 0) == 1 && read(b, buf, sizeof(buf)) == 1);
    CHECK(counts(geteuid(), 0, 0, 6, 1));
    struct iovec iov = {buf, sizeof(buf)};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
    CHECK(sendmsg(a, &msg, 0) == sizeof(buf));
    CHECK(recvmsg(b, &msg, 0) == sizeof(buf));
    CHECK(recv(b, buf, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN);
    CHECK(counts(geteuid(), 0, 0, 22, 17));
    close(a);
    close(b);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    a = socket(AF_INET, SOCK_STREAM, 0);
    addr.sin_port = 0;
    CHECK(!setsockopt(listener, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)));
    CHECK(!bind(listener, (void *)&addr, len) && !listen(listener, 1));
    CHECK(!getsockname(listener, (void *)&addr, &len) && !connect(a, (void *)&addr, len));
    b = accept(listener, NULL, NULL);
    CHECK(has_mark(b, mark) && has_mark(a, 0));
    CHECK(b >= 0 && send(a, "abcd", 4, 0) == 4);
    CHECK(recv(b, buf, 2, MSG_PEEK) == 2 && read(b, buf, 4) == 4);
    CHECK(write(b, "xyz", 3) == 3 && recv(a, buf, 3, 0) == 3);
    CHECK(counts(geteuid(), 0, 0, 29, 24));
    int source = open("/accounting", O_RDONLY);
    CHECK(source >= 0 && sendfile(a, source, NULL, 4) == 4);
    CHECK(recv(b, buf, 4, MSG_WAITALL) == 4 && !memcmp(buf, "\177ELF", 4));
    close(source);
    CHECK(counts(geteuid(), 0, 0, 33, 28));
    FILE *dev = fopen("/proc/net/dev", "r");
    CHECK(dev);
    char line[512];
    int rx, tx;
    CHECK(fgets(line, sizeof(line), dev) && fgets(line, sizeof(line), dev) && fgets(line, sizeof(line), dev));
    CHECK(sscanf(line, " lo: %d %*d %*d %*d %*d %*d %*d %*d %d", &rx, &tx) == 2 && rx == 33 && tx == 33);
    fclose(dev);
    close(a);
    close(b);
    close(listener);
    puts("socket accounting passed");
    return 0;
}
