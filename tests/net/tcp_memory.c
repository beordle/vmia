// Run in an isolated instance. Never write the host's network sysctls.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s (errno %d)\n", __LINE__, #x, errno); return 1; } } while (0)
#define R "/proc/sys/net/ipv4/tcp_rmem"
#define W "/proc/sys/net/ipv4/tcp_wmem"

static int update(const char *path, const char *value, int error, const char *expected) {
    int fd = open(path, O_RDWR | O_TRUNC);
    CHECK(fd >= 0);
    ssize_t n = write(fd, value, strlen(value));
    if (error) CHECK(n == -1 && errno == error);
    else CHECK(n == (ssize_t)strlen(value));
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    char text[64] = {0};
    CHECK(read(fd, text, sizeof(text)) == (ssize_t)strlen(expected));
    CHECK(!strcmp(text, expected));
    CHECK(read(fd, text, sizeof(text)) == 0);
    close(fd);
    return 0;
}

static int option(int fd, int name) {
    int value;
    socklen_t len = sizeof(value);
    return getsockopt(fd, SOL_SOCKET, name, &value, &len) ? -1 : value;
}

int main(void) {
    CHECK(!update(R, "4096 131072 6291456", 0, "4096\t131072\t6291456\n"));
    CHECK(!update(W, "4096 16384 4194304", 0, "4096\t16384\t4194304\n"));
    int old = socket(AF_INET, SOCK_STREAM, 0), udp = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(old >= 0 && udp >= 0);
    int before = option(udp, SO_RCVBUF);
    CHECK(before > 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!update(R, "524288 1048576 3145728", 0, "524288\t1048576\t3145728\n"));
        CHECK(!update(W, "524288 1048576 2097152\n", 0, "524288\t1048576\t2097152\n"));
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(option(old, SO_RCVBUF) == 131072 && option(old, SO_SNDBUF) == 16384);
    CHECK(option(udp, SO_RCVBUF) == before);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    int six = socket(AF_INET6, SOCK_STREAM, 0);
    CHECK(listener >= 0 && six >= 0);
    CHECK(option(listener, SO_RCVBUF) == 1048576 && option(six, SO_SNDBUF) == 1048576);
    CHECK(!update(W, "0", EINVAL, "524288\t1048576\t2097152\n"));
    CHECK(!update(W, "4096 -1", EINVAL, "4096\t1048576\t2097152\n"));
    CHECK(!update(W, "2147483648", EINVAL, "4096\t1048576\t2097152\n"));
    CHECK(!update(R, "4096\t131072", 0, "4096\t131072\t3145728\n"));
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    CHECK(!bind(listener, (void *)&addr, len) && !listen(listener, 1));
    CHECK(!getsockname(listener, (void *)&addr, &len));
    int value = 16384;
    CHECK(!setsockopt(old, SOL_SOCKET, SO_SNDBUF, &value, sizeof(value)));
    CHECK(!connect(old, (void *)&addr, len));
    int accepted = accept(listener, NULL, NULL);
    CHECK(accepted >= 0);
    CHECK(option(old, SO_SNDBUF) == 2 * value);
    CHECK(option(accepted, SO_RCVBUF) == 1048576);
    CHECK(option(accepted, SO_SNDBUF) == 2097152);
    close(old);
    close(accepted);
    close(listener);
    close(six);
    close(udp);
    CHECK(!setuid(10001));
    int fd = open(W, O_WRONLY);
    if (fd >= 0) CHECK(write(fd, "1", 1) == -1 && errno == EPERM);
    else CHECK(errno == EACCES || errno == EPERM);
    puts("TCP memory sysctls, inheritance and buffer locks passed");
    return 0;
}
