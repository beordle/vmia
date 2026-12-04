#include <stdint.h>

enum {
#if defined(__aarch64__)
    OPEN = 56, CLOSE = 57, READ = 63, WRITE = 64, SEEK = 62, FCNTL = 25, FTRUNCATE = 46,
    MEMFD = 279, MMAP = 222, PAIR = 199, SENDTO = 206, SENDMSG = 211, RECVMSG = 212, CLONE = 220, WAIT = 260, EXIT = 94,
#else
    OPEN = 257, CLOSE = 3, READ = 0, WRITE = 1, SEEK = 8, FCNTL = 72, FTRUNCATE = 77,
    MEMFD = 319, MMAP = 9, PAIR = 53, SENDTO = 44, SENDMSG = 46, RECVMSG = 47, CLONE = 56, WAIT = 61, EXIT = 231,
#endif
    READ_ONLY = 0, WRITE_ONLY = 1, READ_WRITE = 2, ACCESS_MODE = 3,
    GET_FD = 1, GET_FL = 3, SET_FL = 4, CLOSE_ON_EXEC = 02000000, NONBLOCK = 04000,
};

static long invoke(long number, long a, long b, long c, long d, long e, long f) {
#if defined(__aarch64__)
    register long x8 __asm__("x8") = number;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
#else
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    register long r9 __asm__("r9") = f;
    __asm__ volatile("syscall" : "+a"(number) : "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return number;
#endif
}

#define P(value) ((long)(uintptr_t)(value))
#define CALL(n, a, b, c) invoke(n, a, b, c, 0, 0, 0)

static _Noreturn void finish(int line) {
    if (line) {
        char message[] = "failed at line 000\n";
        message[15] = (char)('0' + line / 100);
        message[16] = (char)('0' + line / 10 % 10);
        message[17] = (char)('0' + line % 10);
        CALL(WRITE, 2, P(message), sizeof(message) - 1);
    }
    CALL(EXIT, !!line, 0, 0);
    __builtin_trap();
}

#define CHECK(condition) do { if (!(condition)) finish(__LINE__); } while (0)

static long reopen(long fd, int flags) {
    char path[32] = "/proc/self/fd/";
    char digits[12];
    unsigned count = 0;
    do {
        digits[count++] = (char)('0' + fd % 10);
        fd /= 10;
    } while (fd);
    for (unsigned i = 0; i < count; ++i) path[14 + i] = digits[count - i - 1];
    return CALL(OPEN, -100, P(path), flags);
}

static long fd_message(int sock, int writing, unsigned bytes, int *fds, unsigned count) {
    char byte = 's';
    struct { char *data; uint64_t size; } vector = {&byte, bytes};
    struct { uint64_t size; int level, type, fds[2]; } control = {16 + count * sizeof(int), 1, 1, {-1, -1}};
    struct {
        uint64_t name, name_size;
        void *vectors;
        uint64_t vector_count;
        void *control;
        uint64_t control_size, flags;
    } message = {.vectors = &vector, .vector_count = 1, .control = &control, .control_size = sizeof(control)};
    if (writing) {
        for (unsigned i = 0; i < count; ++i) control.fds[i] = fds[i];
        return CALL(SENDMSG, sock, P(&message), 0);
    }
    byte = 0;
    CHECK(CALL(RECVMSG, sock, P(&message), 0x40000000) == 1 && byte == 's');
    CHECK(!(message.flags & 8));
    if (!count) CHECK(message.control_size == 0);
    else {
        CHECK(control.size == 16 + count * sizeof(int) && control.level == 1 && control.type == 1);
        for (unsigned i = 0; i < count; ++i) {
            CHECK(control.fds[i] >= 0 && CALL(FCNTL, control.fds[i], GET_FD, 0) == 1);
            fds[i] = control.fds[i];
        }
    }
    return 1;
}

#if defined(__x86_64__)
// The kernel enters _start without a return address on the stack.
__attribute__((force_align_arg_pointer))
#endif
_Noreturn void _start(void) {
    enum { PAGE = 16384 };
    const char label[] = "proc-fd-reopen";
    char first = 'a', updated = 'z', actual = 0;
    long writer = CALL(MEMFD, P(label), 3, 0);
    CHECK(writer >= 0 && CALL(FTRUNCATE, writer, PAGE, 0) == 0);
    CHECK(CALL(WRITE, writer, P(&first), 1) == 1);
    long reader = reopen(writer, READ_ONLY | CLOSE_ON_EXEC);
    CHECK(reader >= 0 && CALL(FCNTL, reader, GET_FD, 0) == 1);
    CHECK((CALL(FCNTL, reader, GET_FL, 0) & ACCESS_MODE) == READ_ONLY);
    CHECK(CALL(WRITE, reader, P(&updated), 1) == -9);
    CHECK(CALL(SEEK, writer, 0, 1) == 1 && CALL(SEEK, reader, 0, 1) == 0);
    CHECK(CALL(READ, reader, P(&actual), 1) == 1 && actual == first);
    CHECK(CALL(FCNTL, reader, SET_FL, NONBLOCK) == 0);
    CHECK((CALL(FCNTL, reader, GET_FL, 0) & NONBLOCK) && !(CALL(FCNTL, writer, GET_FL, 0) & NONBLOCK));
    CHECK(invoke(MMAP, 0, PAGE, 3, 1, reader, 0) == -13);
    long view = invoke(MMAP, 0, PAGE, 1, 1, reader, 0);
    CHECK(view > 0 && *(const volatile char *)(uintptr_t)view == first);
    long other = reopen(reader, WRITE_ONLY);
    CHECK(other >= 0 && (CALL(FCNTL, other, GET_FL, 0) & ACCESS_MODE) == WRITE_ONLY);
    CHECK(CALL(READ, other, P(&actual), 1) == -9 && CALL(WRITE, other, P(&updated), 1) == 1);
    CHECK(*(const volatile char *)(uintptr_t)view == updated && CALL(SEEK, writer, 0, 1) == 1);
    CHECK(CALL(CLOSE, other, 0, 0) == 0 && CALL(CLOSE, writer, 0, 0) == 0);
    const char success[] = "proc fd reopen: rights, offsets and shared data OK\n";
    CALL(WRITE, 1, P(success), sizeof(success) - 1);

    int pair[2];
    long socket_result = invoke(PAIR, 1, 1, 0, P(pair), 0, 0);
    if (socket_result == -97) finish(0); // Rootless VMIA does not enable Unix sockets.
    CHECK(socket_result == 0);
    // On a Linux stream an empty send must leave the next byte without rights.
    char marker = 's';
    int reader_fd = (int)reader;
    CHECK(fd_message(pair[0], 1, 0, &reader_fd, 1) == 0);
    CHECK(CALL(WRITE, pair[0], P(&marker), 1) == 1 && fd_message(pair[1], 0, 1, 0, 0) == 1);

    // A disconnected socket remains a valid description in an ordered FD bundle.
    int disconnected[2], bundle[2];
    CHECK(invoke(PAIR, 1, 1, 0, P(disconnected), 0, 0) == 0);
    CHECK(CALL(CLOSE, disconnected[1], 0, 0) == 0);
    long read_write = reopen(reader, READ_WRITE);
    CHECK(read_write >= 0);
    int originals[] = {disconnected[0], (int)read_write};
    CHECK(fd_message(pair[0], 1, 1, originals, 2) == 1);
    CHECK(CALL(CLOSE, disconnected[0], 0, 0) == 0 && CALL(CLOSE, read_write, 0, 0) == 0);
    CHECK(fd_message(pair[1], 0, 1, bundle, 2) == 1);
    CHECK(CALL(READ, bundle[0], P(&actual), 1) == 0);
    CHECK(invoke(SENDTO, bundle[0], P(&marker), 1, 0x4000, 0, 0) == -32);
    CHECK((CALL(FCNTL, bundle[1], GET_FL, 0) & ACCESS_MODE) == READ_WRITE);
    CHECK(CALL(SEEK, bundle[1], 0, 1) == 0 && CALL(WRITE, bundle[1], P(&updated), 1) == 1);
    CHECK(CALL(CLOSE, bundle[0], 0, 0) == 0 && CALL(CLOSE, bundle[1], 0, 0) == 0);

    long child = CALL(CLONE, 17, 0, 0);
    CHECK(child >= 0);
    if (!child) {
        CHECK(CALL(CLOSE, pair[0], 0, 0) == 0 && CALL(CLOSE, reader, 0, 0) == 0);
        int received;
        CHECK(fd_message(pair[1], 0, 1, &received, 1) == 1);
        CHECK((CALL(FCNTL, received, GET_FL, 0) & ACCESS_MODE) == READ_ONLY);
        CHECK(CALL(SEEK, received, 0, 1) == 1);
        long reopened = reopen(received, READ_ONLY);
        CHECK(reopened >= 0 && CALL(SEEK, reopened, 0, 1) == 0);
        CHECK(CALL(READ, reopened, P(&actual), 1) == 1 && actual == updated);
        finish(0);
    }
    CHECK(CALL(CLOSE, pair[1], 0, 0) == 0);
    CHECK(fd_message(pair[0], 1, 1, &reader_fd, 1) == 1 && CALL(CLOSE, reader, 0, 0) == 0);
    int status = -1;
    CHECK(CALL(WAIT, child, P(&status), 0) == child && status == 0);
    const char transferred[] = "proc fd reopen: SCM_RIGHTS child OK\n";
    CALL(WRITE, 1, P(transferred), sizeof(transferred) - 1);
    finish(0);
}
