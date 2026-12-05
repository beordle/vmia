// Compare procfs reopening, shared views and SCM_RIGHTS with native Linux.
#include <stdint.h>

#if defined(__aarch64__)
enum { READ = 63, WRITE = 64, CLOSE = 57, OPENAT = 56, LSEEK = 62, FCNTL = 25, TRUNCATE = 46,
       MEMFD = 279, MMAP = 222, MPROTECT = 226, MUNMAP = 215, SOCKETPAIR = 199, SENDMSG = 211,
       RECVMSG = 212, CLONE = 220, WAIT = 260, EXIT = 94, NOFOLLOW = 0100000 };
#else
enum { READ = 0, WRITE = 1, CLOSE = 3, OPENAT = 257, LSEEK = 8, FCNTL = 72, TRUNCATE = 77,
       MEMFD = 319, MMAP = 9, MPROTECT = 10, MUNMAP = 11, SOCKETPAIR = 53, SENDMSG = 46,
       RECVMSG = 47, CLONE = 56, WAIT = 61, EXIT = 231, NOFOLLOW = 0400000 };
#endif

static long syscall6(long nr, long a, long b, long c, long d, long e, long f) {
#if defined(__aarch64__)
    register long x8 __asm__("x8") = nr;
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
    __asm__ volatile("syscall" : "+a"(nr) : "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return nr;
#endif
}

#define P(value) ((long)(uintptr_t)(value))
#define CALL(n, a, b, c) syscall6(n, a, b, c, 0, 0, 0)

static _Noreturn void stop(int status) {
    CALL(EXIT, status, 0, 0);
    __builtin_trap();
}

#define CHECK(test, status) do { if (!(test)) stop(status); } while (0)

static long open_fd(long fd, int flags) {
    char path[] = "/proc/self/fd/0000";
    unsigned digit = 14;
    long divisor = 1;
    while (fd / divisor >= 10) divisor *= 10;
    for (; divisor; divisor /= 10) path[digit++] = (char)('0' + (fd / divisor) % 10);
    path[digit] = 0;
    return CALL(OPENAT, -100, P(path), flags);
}

struct Control { uint64_t len; int32_t level, type, fd, padding; };
struct Message {
    uint64_t name, name_length;
    void *vectors;
    uint64_t count;
    void *control;
    uint64_t control_length, flags;
};

static long transfer(int sock, int fd) {
    char byte = 'r';
    struct { void *base; uint64_t length; } vector = {&byte, 1};
    struct Control control = {20, 1, 1, fd, 0};
    struct Message message = {.vectors = &vector, .count = 1, .control = &control, .control_length = sizeof(control)};
    CHECK(CALL(fd >= 0 ? SENDMSG : RECVMSG, sock, P(&message), 0) == 1, 24);
    CHECK(control.level == 1 && control.type == 1 && control.fd >= 0, 25);
    return control.fd;
}

void _start(void) {
    enum { PAGE = 16384, GETFD = 1, GETFL = 3, ADD_SEALS = 1033, GET_SEALS = 1034,
           SEAL_SEAL = 1, SEAL_SHRINK = 2, SEAL_WRITE = 8 };
    const char name[] = "vmia-reopen";
    long writer = CALL(MEMFD, P(name), 3, 0);
    CHECK(writer >= 0 && writer < 10000 && CALL(TRUNCATE, writer, PAGE, 0) == 0, 1);
    CHECK(CALL(WRITE, writer, P("abc"), 3) == 3, 2);
    long reader = open_fd(writer, 0x80000); // O_RDONLY | O_CLOEXEC
    long second = open_fd(writer, 0);
    CHECK(reader >= 0 && second >= 0 && reader != second, 3);
    CHECK((CALL(FCNTL, writer, GETFL, 0) & 3) == 2 && (CALL(FCNTL, reader, GETFL, 0) & 3) == 0, 4);
    CHECK(CALL(FCNTL, reader, GETFD, 0) == 1, 5);
    CHECK(CALL(LSEEK, writer, 0, 1) == 3 && CALL(LSEEK, reader, 0, 1) == 0, 6);
    char bytes[2];
    CHECK(CALL(READ, reader, P(bytes), 2) == 2 && bytes[0] == 'a' && bytes[1] == 'b', 7);
    CHECK(CALL(LSEEK, second, 0, 1) == 0 && CALL(WRITE, reader, P("x"), 1) == -9, 8);
    CHECK(open_fd(writer, NOFOLLOW) == -40, 9);
    CHECK(syscall6(MMAP, 0, PAGE, 3, 1, reader, 0) == -13, 10);

    long ro = syscall6(MMAP, 0, PAGE, 1, 1, reader, 0);
    long rw = syscall6(MMAP, 0, PAGE, 3, 1, writer, 0);
    CHECK(ro > 0 && rw > 0, 11);
    CHECK(CALL(MPROTECT, ro, PAGE, 3) == -13, 12);
    ((volatile char *)(uintptr_t)rw)[2] = 'z';
    CHECK(((const volatile char *)(uintptr_t)ro)[2] == 'z', 13);
    CHECK(CALL(FCNTL, writer, ADD_SEALS, SEAL_WRITE) == -16, 14);
    CHECK(CALL(MUNMAP, rw, PAGE, 0) == 0, 15);
    CHECK(CALL(FCNTL, writer, ADD_SEALS, SEAL_WRITE | SEAL_SHRINK | SEAL_SEAL) == 0, 16);
    CHECK(open_fd(writer, 0x200) == -1, 17); // O_TRUNC cannot shrink a sealed file.

    int pair[2];
    CHECK(syscall6(SOCKETPAIR, 1, 5, 0, P(pair), 0, 0) == 0, 18);
    long child = CALL(CLONE, 17, 0, 0);
    CHECK(child >= 0, 19);
    if (!child) {
        CALL(CLOSE, writer, 0, 0);
        CALL(CLOSE, reader, 0, 0);
        CALL(CLOSE, second, 0, 0);
        CALL(CLOSE, pair[0], 0, 0);
        long received = transfer(pair[1], -1);
        CHECK((CALL(FCNTL, received, GETFL, 0) & 3) == 0 && CALL(FCNTL, received, GET_SEALS, 0) == 11, 20);
        CHECK(CALL(READ, received, P(bytes), 1) == 1 && bytes[0] == 'z', 21);
        CHECK(CALL(WRITE, received, P("x"), 1) == -9, 22);
        stop(0);
    }
    CALL(CLOSE, pair[1], 0, 0);
    transfer(pair[0], (int)reader);
    int status = -1;
    CHECK(CALL(WAIT, child, P(&status), 0) == child && status == 0 && CALL(LSEEK, reader, 0, 1) == 3, 23);
    const char ok[] = "memfd reopen: access, offsets, mmap seals and SCM_RIGHTS OK\n";
    CALL(WRITE, 1, P(ok), sizeof(ok) - 1);
    stop(0);
}
