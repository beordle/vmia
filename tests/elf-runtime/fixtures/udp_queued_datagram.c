#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static void expect_size(int fd, int expected) {
    int bytes = -1;
    assert(ioctl(fd, FIONREAD, &bytes) == 0 && bytes == expected);
}

int main(void) {
    int receiver = socket(AF_INET, SOCK_DGRAM, 0);
    int sender = socket(AF_INET, SOCK_DGRAM, 0);
    assert(receiver >= 0 && sender >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t address_size = sizeof(address);
    assert(bind(receiver, (struct sockaddr *)&address, address_size) == 0);
    assert(getsockname(receiver, (struct sockaddr *)&address, &address_size) == 0);
    assert(connect(sender, (struct sockaddr *)&address, address_size) == 0);
    int alias = dup(receiver);
    assert(alias >= 0);

    struct pollfd readable = {.fd = receiver, .events = POLLIN};
    expect_size(receiver, 0);
    assert(poll(&readable, 1, 0) == 0);
    assert(send(sender, "", 0, 0) == 0);
    static const char first[] = "first";
    static const char second[] = "longer second datagram";
    assert(send(sender, first, sizeof(first), 0) == sizeof(first));
    assert(send(sender, second, sizeof(second), 0) == sizeof(second));
    assert(poll(&readable, 1, 2000) == 1 && (readable.revents & POLLIN));
    expect_size(receiver, 0);
    expect_size(alias, 0);
    struct timeval stamp;
    assert(ioctl(receiver, 0x8906 /* SIOCGSTAMP */, &stamp) == -1 && errno == ENOENT);

    char bytes[sizeof(second)];
    assert(recv(alias, bytes, sizeof(bytes), 0) == 0);
    assert(poll(&readable, 1, 2000) == 1 && (readable.revents & POLLIN));
    expect_size(receiver, sizeof(first));
    assert(recv(alias, bytes, 1, MSG_PEEK) == 1 && bytes[0] == first[0]);
    expect_size(alias, sizeof(first));
    assert(recv(receiver, bytes, sizeof(bytes), 0) == sizeof(first) && !memcmp(bytes, first, sizeof(first)));
    assert(poll(&readable, 1, 2000) == 1 && (readable.revents & POLLIN));
    expect_size(alias, sizeof(second));
    assert(recv(alias, bytes, sizeof(bytes), 0) == sizeof(second) && !memcmp(bytes, second, sizeof(second)));
    expect_size(receiver, 0);
    assert(poll(&readable, 1, 0) == 0);
    assert(close(alias) == 0 && close(receiver) == 0 && close(sender) == 0);
    puts("UDP FIONREAD reports the next datagram without consuming it");
    return 0;
}
