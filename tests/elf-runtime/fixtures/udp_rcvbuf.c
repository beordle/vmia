#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static void set_budget(int fd, int bytes) {
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes)) == 0);
}

static int get_budget(int fd) {
    int bytes;
    socklen_t size = sizeof(bytes);
    assert(getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bytes, &size) == 0 && size == sizeof(bytes));
    return bytes;
}

static void read_packet(int fd, char *packet, size_t size) {
    struct pollfd ready = {.fd = fd, .events = POLLIN};
    assert(poll(&ready, 1, 2000) == 1 && (ready.revents & POLLIN));
    assert(recv(fd, packet, size, MSG_DONTWAIT) == (ssize_t)size);
}

static int check_max_datagram(int sender, int receiver) {
    enum { payload_size = 65507, send_buffer = 131072 };
    assert(setsockopt(sender, SOL_SOCKET, SO_SNDBUF, &(int){send_buffer}, sizeof(int)) == 0);
    struct sockaddr_in source;
    socklen_t length = sizeof(source);
    assert(getsockname(sender, (struct sockaddr *)&source, &length) == 0 && source.sin_port);
    char *packet = calloc(1, payload_size);
    assert(packet);
    packet[payload_size - 1] = 'z';
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(receiver) == 0);
        assert(send(sender, packet, payload_size, 0) == payload_size);
        _exit(0);
    }
    assert(close(sender) == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    struct pollfd ready = {.fd = receiver, .events = POLLIN};
    int result = poll(&ready, 1, 2000);
    assert(result >= 0);
    if (!result) {
        fputs("empty UDP receive queue dropped the maximum IPv4 datagram\n", stderr);
        free(packet);
        return 1;
    }
    packet[payload_size - 1] = 0;
    struct sockaddr_in from;
    length = sizeof(from);
    assert((ready.revents & POLLIN) &&
           recvfrom(receiver, packet, payload_size, MSG_DONTWAIT, (struct sockaddr *)&from, &length) == payload_size);
    assert(length == sizeof(from) && from.sin_family == AF_INET && from.sin_port == source.sin_port &&
           from.sin_addr.s_addr == source.sin_addr.s_addr);
    assert(packet[payload_size - 1] == 'z');
    free(packet);
    puts("An empty UDP receive queue admits the maximum IPv4 datagram");
    return 0;
}

int main(int argc, char **argv) {
    int receiver = socket(AF_INET, SOCK_DGRAM, 0);
    int sender = socket(AF_INET, SOCK_DGRAM, 0);
    assert(receiver >= 0 && sender >= 0);
    int sender_budget = get_budget(sender);
    set_budget(receiver, 0);
    int minimum = get_budget(receiver);
    assert(minimum > 1 && minimum < 16384);
    set_budget(receiver, 1);
    assert(get_budget(receiver) == minimum);

    struct sockaddr_in local = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(receiver, (struct sockaddr *)&local, sizeof(local)) == 0);
    assert(bind(sender, (struct sockaddr *)&local, sizeof(local)) == 0);
    socklen_t length = sizeof(local);
    assert(getsockname(receiver, (struct sockaddr *)&local, &length) == 0);
    assert(connect(sender, (struct sockaddr *)&local, length) == 0);
    if (argc == 2 && !strcmp(argv[1], "maximum")) {
        int result = check_max_datagram(sender, receiver);
        assert(close(receiver) == 0);
        return result;
    }
    assert(argc == 1);

    size_t oversized = (size_t)minimum + 1;
    char *packet = calloc(1, oversized);
    assert(packet);
    packet[0] = 'x';
    assert(send(sender, packet, oversized, 0) == (ssize_t)oversized);
    read_packet(receiver, packet, oversized);
    assert(packet[0] == 'x');

    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        set_budget(receiver, 2 * minimum);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(get_budget(receiver) == 4 * minimum && get_budget(sender) == sender_budget);

    enum { burst = 12 };
    for (int i = 0; i < burst; ++i) {
        packet[0] = (char)i;
        assert(send(sender, packet, (size_t)minimum, 0) == minimum);
    }
    // Give host loopback queues time to admit the burst before any reads free space.
    usleep(30000);
    int received = 0;
    for (;;) {
        ssize_t count = recv(receiver, packet, (size_t)minimum, MSG_DONTWAIT);
        if (count < 0) {
            assert(errno == EAGAIN);
            break;
        }
        assert(count == minimum && packet[0] == received);
        ++received;
    }
    assert(received > 1 && received < burst);

    assert(send(sender, packet, 0, 0) == 0);
    read_packet(receiver, packet, 0);
    free(packet);
    assert(close(sender) == 0 && close(receiver) == 0);
    puts("UDP receive-buffer bounds and fork-shared settings work");
    return 0;
}
