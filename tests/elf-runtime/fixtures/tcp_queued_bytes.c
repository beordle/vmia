#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static void expect_queued(int fd, int expected) {
    int bytes = -1;
    assert(ioctl(fd, FIONREAD, &bytes) == 0 && bytes == expected);
}

int main(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    int sender = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0 && sender >= 0);
    expect_queued(sender, 0);

    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    assert(bind(listener, (struct sockaddr *)&address, size) == 0);
    assert(listen(listener, 1) == 0);
    int untouched = -1;
    assert(ioctl(listener, FIONREAD, &untouched) == -1 && errno == EINVAL && untouched == -1);
    assert(getsockname(listener, (struct sockaddr *)&address, &size) == 0);
    assert(connect(sender, (struct sockaddr *)&address, size) == 0);
    int receiver = accept(listener, NULL, NULL);
    assert(receiver >= 0 && close(listener) == 0);
    int alias = dup(receiver);
    assert(alias >= 0);
    expect_queued(receiver, 0);
    assert(ioctl(receiver, FIONREAD, NULL) == -1 && errno == EFAULT);

    assert(write(sender, "abcdefgh", 8) == 8 && shutdown(sender, SHUT_WR) == 0);
    struct pollfd readable = {.fd = receiver, .events = POLLIN};
    assert(poll(&readable, 1, 2000) == 1 && (readable.revents & POLLIN));
    expect_queued(receiver, 8);
    expect_queued(alias, 8);

    char bytes[8];
    assert(recv(alias, bytes, 3, MSG_PEEK) == 3 && !memcmp(bytes, "abc", 3));
    expect_queued(receiver, 8);
    assert(read(alias, bytes, 3) == 3 && !memcmp(bytes, "abc", 3));
    expect_queued(receiver, 5);
    assert(close(alias) == 0);
    assert(recv(receiver, bytes, 5, MSG_WAITALL) == 5 && !memcmp(bytes, "defgh", 5));
    expect_queued(receiver, 0);
    assert(read(receiver, bytes, sizeof(bytes)) == 0);
    assert(close(receiver) == 0 && close(sender) == 0);
    puts("TCP FIONREAD observes the shared receive queue without consuming it");
    return 0;
}
