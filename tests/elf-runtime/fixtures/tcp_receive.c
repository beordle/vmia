#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#ifndef TCP_INQ
#define TCP_INQ 36
#endif

enum { large = 128 << 10, burst = 160 << 10, prefix = 72 << 10, buffer_size = 512 << 10 };
static unsigned char payload[burst];

static void open_pair(int pair[2]) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    pair[0] = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0 && pair[0] >= 0);
    assert(setsockopt(listener, SOL_SOCKET, SO_RCVBUF, &(int){buffer_size}, sizeof(int)) == 0);
    assert(setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &(int){buffer_size}, sizeof(int)) == 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(address);
    assert(bind(listener, (struct sockaddr *)&address, length) == 0 && listen(listener, 1) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &length) == 0);
    assert(connect(pair[0], (struct sockaddr *)&address, length) == 0);
    pair[1] = accept(listener, NULL, NULL);
    assert(pair[1] >= 0 && close(listener) == 0);
}

static void send_all(int fd, const unsigned char *bytes, size_t size) {
    for (size_t sent = 0; sent < size;) {
        ssize_t n = send(fd, bytes + sent, size - sent, 0);
        assert(n > 0);
        sent += (size_t)n;
    }
}

static void expect_queued(int fd, int want) {
    for (int tries = 0; tries < 2000; ++tries) {
        int count;
        assert(ioctl(fd, FIONREAD, &count) == 0);
        if (count == want) return;
        usleep(1000);
    }
    assert(!"TCP queue did not reach the expected size");
}

static void *send_later(void *context) {
    int fd = *(const int *)context;
    usleep(50000);
    send_all(fd, payload + prefix, large - prefix);
    assert(shutdown(fd, SHUT_WR) == 0);
    return NULL;
}

static void check_waitall(void) {
    int pair[2];
    open_pair(pair);
    send_all(pair[0], payload, prefix);
    expect_queued(pair[1], prefix);
    pthread_t sender;
    assert(pthread_create(&sender, NULL, send_later, &pair[0]) == 0);
    static unsigned char received[burst];
    memset(received, 1, sizeof(received));
    assert(recv(pair[1], received, sizeof(received), MSG_WAITALL) == large);
    assert(!memcmp(received, payload, large) && received[large] == 1);
    assert(recv(pair[1], received, 1, 0) == 0);
    assert(pthread_join(sender, NULL) == 0);
    assert(close(pair[1]) == 0 && close(pair[0]) == 0);
}

static void check_vectors(void) {
    int pair[2];
    open_pair(pair);
    send_all(pair[0], payload, burst);
    expect_queued(pair[1], burst);
    enum { first = 17, second = 75 << 10 };
    static unsigned char a[first], b[second], c[burst];
    struct iovec vectors[] = {{a, sizeof(a)}, {NULL, 0}, {b, sizeof(b)}, {c, sizeof(c)}};
    struct msghdr message = {.msg_iov = vectors, .msg_iovlen = 4};
    memset(c, 1, sizeof(c));
    assert(recvmsg(pair[1], &message, MSG_PEEK | MSG_DONTWAIT) == burst);
    assert(message.msg_flags == 0);
    assert(!memcmp(a, payload, first) && !memcmp(b, payload + first, second));
    assert(!memcmp(c, payload + first + second, burst - first - second));
    assert(c[burst - first - second] == 1);
    expect_queued(pair[1], burst);

    memset(a, 1, sizeof(a));
    memset(b, 1, sizeof(b));
    memset(c, 1, sizeof(c));
    vectors[3].iov_len = large - first - second;
    assert(setsockopt(pair[1], IPPROTO_TCP, TCP_INQ, &(int){1}, sizeof(int)) == 0);
    union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(sizeof(int))]; } control;
    message.msg_control = control.bytes;
    message.msg_controllen = sizeof(control.bytes);
    assert(recvmsg(pair[1], &message, MSG_DONTWAIT) == large);
    assert(message.msg_flags == 0 && message.msg_controllen == sizeof(control.bytes));
    const struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    assert(header && header->cmsg_level == IPPROTO_TCP && header->cmsg_type == TCP_INQ);
    assert(header->cmsg_len == CMSG_LEN(sizeof(int)));
    int inq;
    memcpy(&inq, CMSG_DATA(header), sizeof(inq));
    assert(inq == burst - large);
    assert(!memcmp(a, payload, first) && !memcmp(b, payload + first, second));
    assert(!memcmp(c, payload + first + second, large - first - second));
    assert(c[large - first - second] == 1);
    assert(recv(pair[1], c, sizeof(c), MSG_DONTWAIT) == burst - large);
    assert(!memcmp(c, payload + large, burst - large));
    assert(recv(pair[1], c, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    assert(close(pair[1]) == 0 && close(pair[0]) == 0);
}

struct MemoryChange {
    int sender, receiver;
    void *tail;
    size_t page;
};

static void *protect_tail(void *context) {
    const struct MemoryChange *change = context;
    expect_queued(change->receiver, 0);
    assert(mprotect(change->tail, change->page, PROT_NONE) == 0);
    send_all(change->sender, payload + prefix, 64);
    assert(shutdown(change->sender, SHUT_WR) == 0);
    return NULL;
}

static void check_mapping_change(void) {
    int pair[2];
    open_pair(pair);
    long page = sysconf(_SC_PAGESIZE);
    assert(page > 0);
    void *tail = mmap(NULL, (size_t)page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(tail != MAP_FAILED);
    send_all(pair[0], payload, prefix);
    expect_queued(pair[1], prefix);
    struct MemoryChange change = {.sender = pair[0], .receiver = pair[1], .tail = tail, .page = (size_t)page};
    pthread_t sender;
    assert(pthread_create(&sender, NULL, protect_tail, &change) == 0);
    static unsigned char received[prefix];
    struct iovec vectors[] = {{received, sizeof(received)}, {tail, 64}};
    struct msghdr message = {.msg_iov = vectors, .msg_iovlen = 2};
    assert(recvmsg(pair[1], &message, MSG_WAITALL) == prefix);
    assert(!memcmp(received, payload, prefix));
    assert(pthread_join(sender, NULL) == 0);
    assert(recv(pair[1], received, 64, MSG_WAITALL) == 64);
    assert(!memcmp(received, payload + prefix, 64));
    assert(recv(pair[1], received, 1, 0) == 0);
    assert(munmap(tail, (size_t)page) == 0);
    assert(close(pair[1]) == 0 && close(pair[0]) == 0);
}

static void check_file_reads(void) {
    int pair[2];
    open_pair(pair);
    int receiver = pair[1];
    static unsigned char received[burst + 1];
    received[large] = 1;
    send_all(pair[0], payload, burst);
    expect_queued(receiver, burst);
    assert(read(receiver, received, large) == large);
    assert(!memcmp(received, payload, large) && received[large] == 1);
    expect_queued(receiver, burst - large);
    assert(read(receiver, received, sizeof(received)) == burst - large);
    assert(!memcmp(received, payload + large, burst - large));

    send_all(pair[0], payload, burst);
    expect_queued(receiver, burst);
    struct iovec invalid[] = {{received, 1}, {(void *)UINTPTR_MAX, 0}, {received + 1, 1}};
    assert(readv(receiver, invalid, 3) == -1 && errno == EFAULT);
    expect_queued(receiver, burst);

    enum { first = 17, second = 75 << 10 };
    static unsigned char a[first], b[second], c[large - first - second + 1];
    c[sizeof(c) - 1] = 1;
    struct iovec vectors[] = {{NULL, 0}, {a, sizeof(a)}, {b, sizeof(b)}, {c, sizeof(c) - 1}};
    assert(readv(receiver, vectors, 4) == large);
    assert(!memcmp(a, payload, sizeof(a)) && !memcmp(b, payload + first, sizeof(b)));
    assert(!memcmp(c, payload + first + second, sizeof(c) - 1) && c[sizeof(c) - 1] == 1);
    assert(read(receiver, received, sizeof(received)) == burst - large);
    assert(!memcmp(received, payload + large, burst - large));

    int alias = dup(receiver);
    assert(alias >= 0 && fcntl(alias, F_SETFL, O_NONBLOCK) == 0);
    assert(read(receiver, received, sizeof(received)) == -1 && errno == EAGAIN);
    assert(readv(receiver, vectors, 4) == -1 && errno == EAGAIN);
    assert(read(alias, NULL, 0) == 0 && readv(alias, vectors, 1) == 0);
    assert(fcntl(alias, F_SETFL, 0) == 0);
    send_all(pair[0], payload, 3);
    assert(shutdown(pair[0], SHUT_WR) == 0);
    assert(readv(alias, vectors, 4) == 3 && !memcmp(a, payload, 3));
    assert(read(receiver, received, sizeof(received)) == 0);
    assert(close(alias) == 0 && close(receiver) == 0 && close(pair[0]) == 0);
    puts("TCP file reads preserve large transfers, vector order and shared nonblocking state");
}

int main(int argc, char **argv) {
    for (size_t i = 0; i < sizeof(payload); ++i) payload[i] = (unsigned char)(i ^ (i >> 8));
    if (argc == 2 && !strcmp(argv[1], "files")) {
        check_file_reads();
        return 0;
    }
    assert(argc == 1);
    check_waitall();
    check_vectors();
    check_mapping_change();
    puts("TCP large reads preserve payload, scatter order, peek and a protected tail");
    return 0;
}
