#include <stdint.h>

enum {
    READ = 63, WRITE = 64, PPOLL = 73, EXIT = 93, SOCKET = 198, BIND = 200, GETSOCKNAME = 204,
    CONNECT = 203, SENDTO = 206, RECVFROM = 207, SENDMSG = 211, RECVMSG = 212,
    AF_INET_GUEST = 2, AF_INET6_GUEST = 10, DGRAM = 2, NONBLOCK = 04000,
    PEEK = 2, TRUNC = 0x20, DONTWAIT = 0x40,
};

static long call(long number, long a, long b, long c, long d, long e, long f) {
    register long x8 __asm__("x8") = number;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}

#define PTR(pointer) ((uintptr_t)(pointer))
#define CHECK(result, code) do { if (!(result)) call(EXIT, code, 0, 0, 0, 0, 0); } while (0)

typedef union {
    struct { uint16_t family, port; unsigned char address[4], padding[8]; } in;
    struct { uint16_t family, port; uint32_t flow; unsigned char address[16]; uint32_t scope; } in6;
} Endpoint;

static int readable(int fd) {
    struct { int32_t fd; int16_t events, returned; } entry = {fd, 1, 0};
    uint64_t timeout[2] = {1, 0};
    return call(PPOLL, PTR(&entry), 1, PTR(timeout), 0, 8, 0) == 1 && (entry.returned & 1);
}

typedef struct {
    uint64_t name;
    uint32_t name_length, padding;
    uint64_t vectors, vector_count, control, control_length;
    uint32_t flags, end_padding;
} Message;

typedef struct { uintptr_t pointer; uint64_t length; } Vector;

static void exchange(int family) {
    Endpoint loopback = {0}, receiver = {0}, sender = {0}, peer = {0};
    uint32_t bytes = family == AF_INET_GUEST ? sizeof(loopback.in) : sizeof(loopback.in6);
    if (family == AF_INET_GUEST) {
        loopback.in.family = family;
        loopback.in.address[0] = 127;
        loopback.in.address[3] = 1;
    } else {
        loopback.in6.family = family;
        loopback.in6.address[15] = 1;
    }
    long rx = call(SOCKET, family, DGRAM | NONBLOCK, 17, 0, 0, 0);
    long tx = call(SOCKET, family, DGRAM | NONBLOCK, 0, 0, 0, 0);
    CHECK(rx >= 0 && tx >= 0, 10);
    CHECK(call(BIND, rx, PTR(&loopback), bytes, 0, 0, 0) == 0 &&
          call(BIND, tx, PTR(&loopback), bytes, 0, 0, 0) == 0, 11);
    uint32_t length = sizeof(receiver);
    CHECK(call(GETSOCKNAME, rx, PTR(&receiver), PTR(&length), 0, 0, 0) == 0 && length == bytes, 12);
    length = sizeof(sender);
    CHECK(call(GETSOCKNAME, tx, PTR(&sender), PTR(&length), 0, 0, 0) == 0 && length == bytes, 13);

    char data[8] = {0};
    const char message[] = "packet";
    CHECK(call(RECVFROM, rx, PTR(data), sizeof(data), DONTWAIT, 0, 0) == -11, 14);
    CHECK(call(SENDTO, tx, PTR(message), 6, 0, PTR(&receiver), bytes) == 6 && readable(rx), 15);
    length = 4; // Linux reports the full sockaddr length even if only the header fits.
    CHECK(call(RECVFROM, rx, PTR(data), 2, PEEK | TRUNC, PTR(&peer), PTR(&length)) == 6 &&
          length == bytes && peer.in.family == family && peer.in.port == sender.in.port &&
          data[0] == 'p' && data[1] == 'a', 16);
    CHECK(call(RECVFROM, rx, PTR(data), sizeof(data), 0, 0, 0) == 6 && data[5] == 't', 17);
    CHECK(call(SENDTO, tx, 0, 0, 0, PTR(&receiver), bytes) == 0 && readable(rx) &&
          call(RECVFROM, rx, 0, 0, 0, 0, 0) == 0, 18);
    Vector out[] = {{PTR(message), 2}, {PTR(message + 2), 4}};
    Message sent = {.name = PTR(&receiver), .name_length = bytes, .vectors = PTR(out), .vector_count = 2};
    CHECK(call(SENDMSG, tx, PTR(&sent), 0, 0, 0, 0) == 6 && readable(rx), 21);
    Vector input[] = {{PTR(data), 1}, {PTR(data + 2), 2}};
    Message received = {.name = PTR(&peer), .name_length = sizeof(peer), .vectors = PTR(input), .vector_count = 2};
    CHECK(call(RECVMSG, rx, PTR(&received), TRUNC, 0, 0, 0) == 6 && received.flags == TRUNC &&
          received.name_length == bytes && peer.in.port == sender.in.port &&
          data[0] == 'p' && data[2] == 'a' && data[3] == 'c', 22);
    CHECK(call(CONNECT, tx, PTR(&receiver), bytes, 0, 0, 0) == 0 &&
          call(WRITE, tx, PTR(message), 6, 0, 0, 0) == 6 && readable(rx) &&
          call(READ, rx, PTR(data), sizeof(data), 0, 0, 0) == 6 && data[5] == 't', 19);
}

_Noreturn void _start(void) {
    exchange(AF_INET_GUEST);
    exchange(AF_INET6_GUEST);
    const char success[] = "UDP IPv4/IPv6 datagrams OK\n";
    CHECK(call(WRITE, 1, PTR(success), sizeof(success) - 1, 0, 0, 0) == sizeof(success) - 1, 20);
    call(EXIT, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}
