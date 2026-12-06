#include <stdint.h>

#if defined(__x86_64__)
enum {
    N_READ = 0, N_WRITE = 1, N_CLOSE = 3, N_IOCTL = 16, N_WRITEV = 20, N_DUP = 32,
    N_SOCKET = 41, N_CONNECT = 42, N_SENDTO = 44, N_RECVFROM = 45, N_SHUTDOWN = 48,
    N_BIND = 49, N_LISTEN = 50, N_GETSOCKNAME = 51, N_GETPEERNAME = 52, N_GETSOCKOPT = 55,
    N_FCNTL = 72, N_EXIT = 231, N_WAIT = 232, N_CTL = 233, N_PPOLL = 271, N_ACCEPT4 = 288, N_EPOLL = 291,
};
typedef struct __attribute__((packed)) { uint32_t flags; uint64_t token; } Event;
__asm__(".text\n.global _start\n_start: call run_tests\nud2\n");

static long syscall6(long number, long a, long b, long c, long d, long e, long f) {
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "+a"(number) : "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return number;
}
#else
enum {
    N_EPOLL = 20, N_CTL = 21, N_WAIT = 22, N_DUP = 23, N_FCNTL = 25, N_IOCTL = 29,
    N_CLOSE = 57, N_READ = 63, N_WRITE = 64, N_WRITEV = 66, N_PPOLL = 73, N_EXIT = 94,
    N_SOCKET = 198, N_BIND = 200, N_LISTEN = 201, N_CONNECT = 203, N_GETSOCKNAME = 204,
    N_GETPEERNAME = 205, N_SENDTO = 206, N_RECVFROM = 207, N_GETSOCKOPT = 209, N_SHUTDOWN = 210,
    N_ACCEPT4 = 242,
};
typedef struct { uint32_t flags; uint64_t token; } Event;
__asm__(".text\n.global _start\n_start: b run_tests\n");

static long syscall6(long number, long a, long b, long c, long d, long e, long f) {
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
#endif

enum { IN = 1, OUT = 4, ERR = 8, HUP = 16, RDHUP = 0x2000, NONBLOCK = 04000, CLOEXEC = 02000000 };
typedef struct { uint16_t family; unsigned char bytes[26]; } Address;
typedef struct { const void *base; uint64_t length; } Vector;

#define PTR(pointer) ((uintptr_t)(pointer))
static long call(long number, long a, long b, long c) { return syscall6(number, a, b, c, 0, 0, 0); }
static _Noreturn void finish(int status) {
    call(N_EXIT, status, 0, 0);
    __builtin_trap();
}
#define CHECK(condition, status) do { if (!(condition)) finish(status); } while (0)

static void add_watch(int epoll, int fd, uint32_t flags, uint64_t token) {
    Event event = {.flags = flags, .token = token};
    CHECK(syscall6(N_CTL, epoll, 1, fd, PTR(&event), 0, 0) == 0, 100);
}

static uint32_t wait_watch(int epoll, uint64_t token) {
    Event event;
    CHECK(syscall6(N_WAIT, epoll, PTR(&event), 1, 2000, 0, 8) == 1 && event.token == token, 101);
    return event.flags;
}

static void delete_watch(int epoll, int fd) { CHECK(call(N_CTL, epoll, 2, fd) == 0, 102); }

static int socket_error(int socket) {
    uint32_t length = 4;
    int error = -1;
    CHECK(syscall6(N_GETSOCKOPT, socket, 1, 4, PTR(&error), PTR(&length), 0) == 0 && length == 4, 103);
    return error;
}

static void receive(int socket, int epoll, const char *expected, unsigned length) {
    char bytes[64];
    CHECK(length <= sizeof(bytes), 104);
    for (unsigned received = 0; received < length;) {
        CHECK(wait_watch(epoll, 47) & IN, 105);
        long count = call(N_READ, socket, PTR(bytes + received), length - received);
        CHECK(count > 0, 106);
        received += count;
    }
    for (unsigned i = 0; i < length; ++i) CHECK(bytes[i] == expected[i], 107);
    CHECK(wait_watch(epoll, 47) & RDHUP, 108);
    Address source;
    uint32_t source_length = sizeof(source);
    CHECK(syscall6(N_RECVFROM, socket, PTR(bytes), sizeof(bytes), 0x40, PTR(&source), PTR(&source_length)) == 0 &&
          source_length == 0, 109);
}

static void exchange(int family) {
    Address address = {.family = (uint16_t)family};
    uint32_t address_length = family == 2 ? 16 : 28;
    if (family == 2) { address.bytes[2] = 127; address.bytes[5] = 1; }
    else address.bytes[21] = 1;
    int listener = (int)call(N_SOCKET, family, 1 | NONBLOCK | CLOEXEC, 0);
    int client = (int)call(N_SOCKET, family, 1 | (family == 2 ? NONBLOCK : 0), 6);
    int epoll = (int)call(N_EPOLL, CLOEXEC, 0, 0);
    CHECK(listener >= 0 && client >= 0 && epoll >= 0, 110);
    CHECK(call(N_BIND, listener, 1, address_length) == -14, 111);
    CHECK(call(N_BIND, listener, PTR(&address), address_length) == 0, 112);
    CHECK(call(N_LISTEN, listener, 8, 0) == 0 && call(N_ACCEPT4, listener, 0, 0) == -11, 113);
    CHECK(call(N_GETSOCKNAME, listener, PTR(&address), PTR(&address_length)) == 0 &&
          (address.bytes[0] || address.bytes[1]) && address.family == family, 114);

    add_watch(epoll, listener, IN, 43);
    long connecting = call(N_CONNECT, client, PTR(&address), address_length);
    CHECK(connecting == 0 || (family == 2 && connecting == -115), 115);
    CHECK(wait_watch(epoll, 43) & IN, 116);
    Address peer = {.bytes = {0xff}};
    uint32_t peer_length = 2;
    int server = (int)syscall6(N_ACCEPT4, listener, PTR(&peer), PTR(&peer_length), NONBLOCK | CLOEXEC, 0, 0);
    CHECK(server >= 0 && peer_length == address_length && peer.family == family && peer.bytes[0] == 0xff, 117);
    CHECK(call(N_FCNTL, server, 1, 0) == 1 && call(N_FCNTL, server, 3, 0) == (NONBLOCK | 2), 118);
    delete_watch(epoll, listener);

    add_watch(epoll, client, OUT, 45);
    CHECK(wait_watch(epoll, 45) & OUT, 119);
    CHECK(socket_error(client) == 0, 120);
    peer_length = sizeof(peer);
    CHECK(call(N_GETPEERNAME, client, PTR(&peer), PTR(&peer_length)) == 0 && peer_length == address_length &&
          peer.family == family && peer.bytes[0] == address.bytes[0] && peer.bytes[1] == address.bytes[1], 121);
    delete_watch(epoll, client);

    int alias = (int)call(N_DUP, client, 0, 0), off = 0;
    CHECK(alias >= 0 && call(N_IOCTL, alias, 0x5421, PTR(&off)) == 0 && call(N_FCNTL, client, 3, 0) == 2, 122);
    CHECK(call(N_FCNTL, client, 4, NONBLOCK) == 0 && call(N_FCNTL, alias, 3, 0) == (NONBLOCK | 2) &&
          call(N_CLOSE, alias, 0, 0) == 0, 123);

    const char request[] = "GET / HTTP/1.0\r\n\r\n", response[] = "HTTP/1.0 200 OK\r\nContent-Length: 2\r\n\r\n42";
    add_watch(epoll, server, IN | RDHUP, 47);
    CHECK(syscall6(N_SENDTO, client, PTR(request), sizeof(request) - 1, 0x4000,
                   PTR(&address), address_length) == sizeof(request) - 1 &&
          call(N_SHUTDOWN, client, 1, 0) == 0, 124);
    receive(server, epoll, request, sizeof(request) - 1);
    delete_watch(epoll, server);

    add_watch(epoll, client, IN | RDHUP, 47);
    const Vector vectors[] = {{response, 8}, {response + 8, sizeof(response) - 9}};
    CHECK(call(N_WRITEV, server, PTR(vectors), 2) == sizeof(response) - 1 && call(N_SHUTDOWN, server, 1, 0) == 0, 125);
    receive(client, epoll, response, sizeof(response) - 1);
    CHECK(call(N_CLOSE, client, 0, 0) == 0 && call(N_CLOSE, server, 0, 0) == 0 &&
          call(N_CLOSE, listener, 0, 0) == 0 && call(N_CLOSE, epoll, 0, 0) == 0, 126);
}

static void refused_connection(void) {
    Address address = {.family = 2, .bytes = {0, 0, 127, 0, 0, 1}};
    uint32_t length = 16;
    int bound = (int)call(N_SOCKET, 2, 1 | CLOEXEC, 0);
    int client = (int)call(N_SOCKET, 2, 1 | NONBLOCK | CLOEXEC, 0);
    int queue = (int)call(N_EPOLL, CLOEXEC, 0, 0);
    CHECK(bound >= 0 && client >= 0 && queue >= 0, 128);
    CHECK(call(N_BIND, bound, PTR(&address), length) == 0 &&
          call(N_GETSOCKNAME, bound, PTR(&address), PTR(&length)) == 0 &&
          call(N_CLOSE, bound, 0, 0) == 0, 129);
    long result = call(N_CONNECT, client, PTR(&address), length);
    CHECK(result == -115 || result == -111, 130);
    if (result == -115) {
        add_watch(queue, client, OUT, 49);
        CHECK(wait_watch(queue, 49) & (ERR | HUP | OUT), 131);
        CHECK(socket_error(client) == 111 && socket_error(client) == 0, 132);
    }
    CHECK(call(N_CLOSE, client, 0, 0) == 0 && call(N_CLOSE, queue, 0, 0) == 0, 133);
}

#ifdef SOCKS_FIN_PROBE
static void socks_fin(void) {
    const Address target = {.family = 2, .bytes = {0, 80, 192, 0, 2, 14}};
    int client = (int)call(N_SOCKET, 2, 1 | NONBLOCK | CLOEXEC, 6);
    int epoll = (int)call(N_EPOLL, CLOEXEC, 0, 0);
    CHECK(client >= 0 && epoll >= 0, 140);
    long connecting = call(N_CONNECT, client, PTR(&target), 16);
    CHECK(connecting == -115 || connecting == 0, 141);

    // Observe the actual receive-side FIN before checking write readiness.
    struct { int32_t fd; int16_t events, revents; } poll_fd = {.fd = client, .events = RDHUP};
    int64_t remaining[] = {3, 0};
    CHECK(call(N_PPOLL, PTR(&poll_fd), 1, PTR(remaining)) == 1 && poll_fd.revents == RDHUP, 142);
    poll_fd.events = OUT;
    remaining[0] = 3;
    remaining[1] = 0;
    CHECK(call(N_PPOLL, PTR(&poll_fd), 1, PTR(remaining)) == 1 && poll_fd.revents == OUT, 143);
    CHECK(socket_error(client) == 0, 144);

    add_watch(epoll, client, IN | OUT | RDHUP, 51);
    CHECK(wait_watch(epoll, 51) == (IN | OUT | RDHUP), 145);
    char data;
    CHECK(call(N_READ, client, PTR(&data), 1) == 1 && data == 'f', 146);
    CHECK(call(N_READ, client, PTR(&data), 1) == 0, 147);
    CHECK(call(N_WRITE, client, PTR("a"), 1) == 1, 148);
    CHECK(call(N_CLOSE, client, 0, 0) == 0 && call(N_CLOSE, epoll, 0, 0) == 0, 149);
}
#endif

__attribute__((used)) static _Noreturn void run_tests(void) {
#ifdef SOCKS_FIN_PROBE
    socks_fin();
    const char socks_ok[] = "SOCKS5 FIN preserves writable readiness and delivers EOF\n";
    CHECK(call(N_WRITE, 1, PTR(socks_ok), sizeof(socks_ok) - 1) == sizeof(socks_ok) - 1, 150);
    finish(0);
#endif
    exchange(2);
    exchange(10);
    refused_connection();
    const char ok[] = "TCP HTTP over IPv4 and IPv6, epoll and half-close OK\n";
    CHECK(call(N_WRITE, 1, PTR(ok), sizeof(ok) - 1) == sizeof(ok) - 1, 127);
    finish(0);
}
