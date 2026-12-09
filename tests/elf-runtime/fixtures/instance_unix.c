#include <stdint.h>

enum {
#if defined(__aarch64__)
    OPEN = 56, READ = 63, WRITE = 64, CLOSE = 57, EXIT = 94, CLONE = 220, UNLINK = 35,
    SOCKET = 198, PAIR = 199, BIND = 200, LISTEN = 201, CONNECT = 203, NAME = 204, ACCEPT = 242,
    SENDMSG = 211, RECVMSG = 212, FCNTL = 25, IOCTL = 29, PPOLL = 73, EVENTFD = 19,
    GETPID = 172, GETPPID = 173, SETPGID = 154, GETPGID = 155, GETSID = 156, SETSID = 157,
    PIPE = 59, WAIT = 260, READV = 65, GETOPT = 209, GETUID = 174, GETGID = 176, SIGACTION = 134,
    KILL = 129, SIGMASK = 135, CHMOD = 53,
    EPOLL_CREATE = 20, EPOLL_CTL = 21, EPOLL_WAIT = 22,
#else
    OPEN = 257, READ = 0, WRITE = 1, CLOSE = 3, EXIT = 231, CLONE = 56, UNLINK = 263,
    SOCKET = 41, PAIR = 53, BIND = 49, LISTEN = 50, CONNECT = 42, NAME = 51, ACCEPT = 288,
    SENDMSG = 46, RECVMSG = 47, FCNTL = 72, IOCTL = 16, PPOLL = 271, EVENTFD = 290,
    GETPID = 39, GETPPID = 110, SETPGID = 109, GETPGID = 121, GETSID = 124, SETSID = 112,
    PIPE = 293, WAIT = 61, READV = 19, GETOPT = 55, GETUID = 102, GETGID = 104, SIGACTION = 13, CHMOD = 268,
    KILL = 62, EPOLL_CREATE = 291, EPOLL_CTL = 233, EPOLL_WAIT = 232,
#endif
};

static long invoke5(long nr, long a, long b, long c, long d, long e) {
#if defined(__aarch64__)
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4) : "memory");
    return x0;
#else
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    __asm__ volatile("syscall" : "+a"(nr) : "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8) : "rcx", "r11", "memory");
    return nr;
#endif
}

static long invoke(long nr, long a, long b, long c, long d) {
    return invoke5(nr, a, b, c, d, 0);
}

#define P(value) ((long)(uintptr_t)(value))
#define CALL(n, a, b, c) invoke(n, a, b, c, 0)

static _Noreturn void stop(int status) {
    if (status && status != 37) {
        char failure[] = "fixture status 000\n";
        failure[15] = (char)('0' + (status / 100) % 10);
        failure[16] = (char)('0' + (status / 10) % 10);
        failure[17] = (char)('0' + status % 10);
        CALL(WRITE, 2, P(failure), sizeof(failure) - 1);
    }
    CALL(EXIT, status, 0, 0);
    __builtin_trap();
}

#define CHECK(test, status) do { if (!(test)) stop(status); } while (0)

static void send_byte(int fd, char byte) {
    CHECK(CALL(WRITE, fd, P(&byte), 1) == 1, 31);
}

static char read_byte(int fd) {
    char byte;
    CHECK(CALL(READ, fd, P(&byte), 1) == 1, 32);
    return byte;
}

static int release_file(void) {
    const char path[] = "/etc/alpine-release";
    long file = invoke(OPEN, -100, P(path), 0, 0);
    CHECK(file >= 0, 33);
    return (int)file;
}

static void copy_to(int file, int output) {
    char contents[64];
    long bytes = CALL(READ, file, P(contents), sizeof(contents));
    CHECK(bytes > 0 && CALL(WRITE, output, P(contents), bytes) == bytes, 34);
}

static void release_to(int output) {
    copy_to(release_file(), output);
}

static int pass_right(int sock, int sending_fd) {
    char byte = 'r';
    struct { void *base; uint64_t length; } vector = {&byte, 1};
    struct { uint64_t length; int32_t level, type, fd, padding; } control = {20, 1, 1, -1, 0};
    struct {
        uint64_t name, name_length;
        void *vectors;
        uint64_t count;
        void *control;
        uint64_t control_length, flags;
    } message = {.vectors = &vector, .count = 1, .control = &control, .control_length = sizeof(control)};
    if (sending_fd >= 0) {
        control.fd = sending_fd;
        CHECK(CALL(SENDMSG, sock, P(&message), 0) == 1, 45);
        CHECK(CALL(CLOSE, sending_fd, 0, 0) == 0, 46);
        return -1;
    } else {
        byte = 0;
        CHECK(CALL(RECVMSG, sock, P(&message), 0x40000000) == 1 && byte == 'r', 47);
        CHECK(control.fd >= 0 && control.length == 20 && control.level == 1 && control.type == 1, 48);
        CHECK(CALL(FCNTL, control.fd, 1, 0) == 1, 49);
        return control.fd;
    }
}

static void rights(int sock, int sending) {
    if (sending) {
        int file = release_file();
        read_byte(file); // The receiver must inherit the advanced file offset.
        pass_right(sock, file);
    } else {
        copy_to(pass_right(sock, -1), 1);
    }
}

static void test_pty(void) {
    const char null_path[] = "/dev/null";
    long null_fd = invoke(OPEN, -100, P(null_path), 2, 0);
    char discarded = 'd';
    CHECK(null_fd >= 0 && CALL(WRITE, null_fd, P(&discarded), 1) == 1 &&
          CALL(READ, null_fd, P(&discarded), 1) == 0, 69);
    CHECK(CALL(CLOSE, null_fd, 0, 0) == 0, 70);
    const char multiplexer[] = "/dev/ptmx";
    long master = invoke(OPEN, -100, P(multiplexer), 2 | 00000400 | 02000000, 0);
    CHECK(master >= 0, 50);
    uint32_t number;
    CHECK(CALL(IOCTL, master, (int32_t)0x80045430, P(&number)) == 0, 51);
    char slave_path[20] = "/dev/pts/";
    char digits[10];
    unsigned size = 0;
    do {
        digits[size++] = (char)('0' + number % 10);
        number /= 10;
    } while (number);
    for (unsigned i = 0; i < size; ++i) slave_path[9 + i] = digits[size - i - 1];
    CHECK(invoke(OPEN, -100, P(slave_path), 2 | 00000400, 0) == -5, 52);
    int unlocked = 0;
    CHECK(CALL(IOCTL, master, 0x40045431, P(&unlocked)) == 0, 53);
    long slave = invoke(OPEN, -100, P(slave_path), 2 | 00000400, 0);
    CHECK(slave >= 0, 54);
    uint16_t size_set[] = {24, 80, 640, 480}, size_got[4];
    CHECK(CALL(IOCTL, master, 0x5414, P(size_set)) == 0, 55);
    CHECK(CALL(IOCTL, slave, 0x5413, P(size_got)) == 0 && size_got[0] == 24 && size_got[1] == 80, 56);
    int pair[2];
    CHECK(invoke(PAIR, 1, 1, 0, P(pair)) == 0, 127);
    pass_right(pair[0], (int)slave);
    slave = pass_right(pair[1], -1);
    uint32_t mode[9], got[9];
    CHECK(CALL(IOCTL, slave, 0x5401, P(mode)) == 0, 107);
    uint32_t local = mode[3];
    mode[3] &= ~0x8u; // ECHO.
    CHECK(CALL(IOCTL, slave, 0x5402, P(mode)) == 0 &&
          CALL(IOCTL, master, 0x5401, P(got)) == 0 && !(got[3] & 0x8u), 108);
    mode[3] = local;
    CHECK(CALL(IOCTL, slave, 0x5402, P(mode)) == 0, 109);
    const char output[] = "bc";
    CHECK(CALL(WRITE, slave, P(output), 2) == 2, 110);
    struct { int32_t fd; uint16_t events, received; } input = {(int32_t)master, 1, 0};
    int64_t wait[] = {1, 0};
    CHECK(CALL(PPOLL, P(&input), 1, P(wait)) == 1 && input.received == 1, 60);
    char first, second;
    const struct { void *base; uint64_t length; } vectors[] = {{&first, 1}, {&second, 1}};
    CHECK(CALL(READV, master, P(vectors), 2) == 2 && first == 'b' && second == 'c', 57);
    const char line[] = "a\n";
    CHECK(CALL(WRITE, master, P(line), 2) == 2, 58);
    CHECK(read_byte((int)slave) == 'a' && read_byte((int)slave) == '\n', 59);
}

static void test_poll(void) {
    struct { int32_t fd; uint16_t events, received; } input[] = {
        {-1, 1, 0xffff}, {254, 1, 0}, {0, 1, 0},
    };
    int64_t delay[] = {0, 20000000};
    CHECK(CALL(PPOLL, P(input), 3, P(delay)) == 1 && !input[0].received &&
          input[1].received == 0x20 && !input[2].received, 61);
    delay[0] = 0;
    delay[1] = 20000000;
    CHECK(CALL(PPOLL, P(input + 2), 1, P(delay)) == 0 && !input[2].received &&
          !delay[0] && !delay[1], 62);
    long counter = CALL(EVENTFD, 1, 0, 0);
    CHECK(counter >= 0, 63);
    input[0].fd = (int32_t)counter;
    input[0].events = 1 | 4;
    CHECK(CALL(PPOLL, P(input), 1, P(delay)) == 1 && input[0].received == (1 | 4), 64);
    uint64_t value;
    CHECK(CALL(READ, counter, P(&value), sizeof(value)) == sizeof(value) && value == 1, 65);
    CHECK(CALL(PPOLL, P(input), 1, P(delay)) == 1 && input[0].received == 4, 66);
    const char ready[] = "ready\n";
    CHECK(CALL(WRITE, 1, P(ready), sizeof(ready) - 1) == sizeof(ready) - 1, 67);
    CHECK(CALL(PPOLL, P(input + 2), 1, 0) == 1 && input[2].received == 1 && read_byte(0) == 'r', 68);
}

static void wait_clean(long child, int error) {
    int status;
    CHECK(invoke(WAIT, child, P(&status), 0, 0) == child && status == 0, error);
}

static void test_job_control(void) {
    const char multiplexer[] = "/dev/ptmx", controlling[] = "/dev/tty";
    long master = invoke(OPEN, -100, P(multiplexer), 2 | 00000400, 0);
    CHECK(master >= 0, 72);
    int value = 0;
    CHECK(CALL(IOCTL, master, 0x40045431, P(&value)) == 0, 73);
    long slave = CALL(IOCTL, master, 0x5441, 2 | 00000400);
    CHECK(slave >= 0, 74);
    int from_session[2], to_session[2], from_job[2], to_job[2];
    CHECK(CALL(PIPE, P(from_session), 0, 0) == 0 && CALL(PIPE, P(to_session), 0, 0) == 0 &&
          CALL(PIPE, P(from_job), 0, 0) == 0 && CALL(PIPE, P(to_job), 0, 0) == 0, 75);

    long session = invoke(CLONE, 17, 0, 0, 0);
    CHECK(session >= 0, 76);
    if (session) {
        CALL(CLOSE, from_session[1], 0, 0);
        CALL(CLOSE, to_session[0], 0, 0);
        CALL(CLOSE, from_job[0], 0, 0);
        CALL(CLOSE, from_job[1], 0, 0);
        CALL(CLOSE, to_job[0], 0, 0);
        CALL(CLOSE, to_job[1], 0, 0);
        CHECK(read_byte(from_session[0]) == 'f', 77);
        CHECK(CALL(IOCTL, master, 0x5429, P(&value)) == 0 && value == session, 78);
        CHECK(CALL(IOCTL, master, 0x540f, P(&value)) == 0 && value == session, 79);
        long stranger = invoke(CLONE, 17, 0, 0, 0);
        CHECK(stranger >= 0, 80);
        if (!stranger) {
            CHECK(CALL(SETSID, 0, 0, 0) > 0, 81);
            CHECK(CALL(IOCTL, slave, 0x540e, 0) == -1, 82);
            stop(0);
        }
        wait_clean(stranger, 83);
        send_byte(to_session[1], 'f');
        CHECK(read_byte(from_session[0]) == 'g', 84);
        CHECK(CALL(IOCTL, master, 0x540f, P(&value)) == 0 && value > 0 && value != session, 85);
        send_byte(to_session[1], 'g');
        wait_clean(session, 86);
        CHECK(CALL(IOCTL, master, 0x5429, P(&value)) == -25, 87);
        return;
    }
    CALL(CLOSE, from_session[0], 0, 0);
    CALL(CLOSE, to_session[1], 0, 0);
    CHECK(CALL(CLOSE, master, 0, 0) == 0, 88);
    long own = CALL(GETPID, 0, 0, 0);
    CHECK(CALL(SETSID, 0, 0, 0) == own, 89);
    CHECK(invoke(OPEN, -100, P(controlling), 2 | 00000400, 0) == -6, 90);
    CHECK(CALL(IOCTL, slave, 0x540e, 0) == 0, 91);
    long terminal = invoke(OPEN, -100, P(controlling), 2 | 00000400, 0);
    CHECK(terminal >= 0 && CALL(IOCTL, terminal, 0x5429, P(&value)) == 0 && value == own, 92);
    send_byte(from_session[1], 'f');
    CHECK(read_byte(to_session[0]) == 'f', 93);
    long member = invoke(CLONE, 17, 0, 0, 0);
    CHECK(member >= 0, 94);
    if (!member) {
        CALL(CLOSE, from_session[1], 0, 0);
        CALL(CLOSE, to_session[0], 0, 0);
        CALL(CLOSE, from_job[0], 0, 0);
        CALL(CLOSE, to_job[1], 0, 0);
        CHECK(read_byte(to_job[0]) == 'g', 95);
        long pid = CALL(GETPID, 0, 0, 0);
        CHECK(CALL(GETPPID, 0, 0, 0) == own && CALL(GETSID, 0, 0, 0) == own, 96);
        CHECK(CALL(GETPGID, 0, 0, 0) == pid, 97);
        CHECK(CALL(IOCTL, terminal, 0x540f, P(&value)) == 0 && value == pid, 98);
        CHECK(CALL(IOCTL, slave, 0x5422, 0) == 0, 99);
        CHECK(invoke(OPEN, -100, P(controlling), 2 | 00000400, 0) == -6, 100);
        send_byte(from_job[1], 'g');
        CHECK(read_byte(to_job[0]) == 'x', 101);
        stop(0);
    }
    CALL(CLOSE, from_job[1], 0, 0);
    CALL(CLOSE, to_job[0], 0, 0);
    CHECK(CALL(SETPGID, member, member, 0) == 0 && CALL(GETPGID, member, 0, 0) == member, 102);
    value = (int)member;
    CHECK(CALL(IOCTL, terminal, 0x5410, P(&value)) == 0, 103);
    send_byte(to_job[1], 'g');
    CHECK(read_byte(from_job[0]) == 'g', 104);
    send_byte(from_session[1], 'g');
    CHECK(read_byte(to_session[0]) == 'g', 105);
    send_byte(to_job[1], 'x');
    wait_clean(member, 106);
    stop(0);
}

static void test_pty_hangup(void) {
    const char multiplexer[] = "/dev/ptmx", controlling[] = "/dev/tty";
    long master = invoke(OPEN, -100, P(multiplexer), 2 | 00000400, 0);
    CHECK(master >= 0, 114);
    int unlocked = 0;
    CHECK(CALL(IOCTL, master, 0x40045431, P(&unlocked)) == 0, 115);
    long slave = CALL(IOCTL, master, 0x5441, 2 | 00000400);
    CHECK(slave >= 0, 116);
    int ready[2], hung_up[2];
    CHECK(CALL(PIPE, P(ready), 0, 0) == 0 && CALL(PIPE, P(hung_up), 0, 0) == 0, 117);
    long child = invoke(CLONE, 17, 0, 0, 0);
    CHECK(child >= 0, 118);
    if (child) {
        CALL(CLOSE, ready[1], 0, 0);
        CALL(CLOSE, hung_up[0], 0, 0);
        CHECK(read_byte(ready[0]) == 'r', 119);
        CHECK(CALL(CLOSE, master, 0, 0) == 0, 120);
        send_byte(hung_up[1], 'h');
        wait_clean(child, 121);
        return;
    }
    CALL(CLOSE, ready[0], 0, 0);
    CALL(CLOSE, hung_up[1], 0, 0);
    CHECK(CALL(CLOSE, master, 0, 0) == 0 && CALL(SETSID, 0, 0, 0) > 0, 122);
    const uint64_t ignored[4] = {1, 0, 0, 0};
    CHECK(invoke(SIGACTION, 1, P(ignored), 0, sizeof(uint64_t)) == 0, 123);
    CHECK(CALL(IOCTL, slave, 0x540e, 0) == 0, 124);
    send_byte(ready[1], 'r');
    CHECK(read_byte(hung_up[0]) == 'h', 125);
    CHECK(invoke(OPEN, -100, P(controlling), 2 | 00000400, 0) == -6, 126);
    stop(0);
}

#if defined(__aarch64__)
static volatile int handled_signals;

static void handle_term(int number, const int32_t *info, uint64_t *context) {
    uint64_t mask;
    CHECK(number == 15 && info[0] == number && info[4] == CALL(GETPID, 0, 0, 0), 128);
    CHECK(invoke(SIGMASK, 0, 0, P(&mask), 8) == 0 && (mask & (UINT64_C(1) << 14)), 129);
    ++handled_signals;
    // uc_mcontext begins at byte 176, immediately followed by fault_address and x0.
    context[23] = 42;
}

static void test_signal_return(void) {
    uintptr_t handler = (uintptr_t)handle_term;
    // This static PIE has no dynamic linker to relocate a constant table.
    __asm__ volatile("" : "+r"(handler));
    uint64_t action[] = {handler, 4, 0, 0};
    long pid = CALL(GETPID, 0, 0, 0);
    CHECK(invoke(SIGACTION, 15, P(action), 0, 8) == 0, 130);
    CHECK(CALL(KILL, pid, 15, 0) == 42 && handled_signals == 1, 131);
    uint64_t mask = UINT64_C(1) << 14;
    CHECK(invoke(SIGMASK, 0, P(&mask), 0, 8) == 0, 132);
    CHECK(CALL(KILL, pid, 15, 0) == 0 && handled_signals == 1, 133);
    CHECK(invoke(SIGMASK, 1, P(&mask), 0, 8) == 42 && handled_signals == 2, 134);
    mask = 1;
    CHECK(invoke(SIGMASK, 0, 0, P(&mask), 8) == 0 && mask == 0, 135);
    long child = invoke(CLONE, 17, 0, 0, 0);
    CHECK(child >= 0, 136);
    if (!child) {
        action[0] = action[1] = 0;
        CHECK(invoke(SIGACTION, 15, P(action), 0, 8) == 0, 137);
        CALL(KILL, CALL(GETPID, 0, 0, 0), 15, 0);
        stop(138);
    }
    int status;
    CHECK(invoke(WAIT, child, P(&status), 0, 0) == child && status == 15, 139);
}
#endif

struct UnixAddress { uint16_t family; char path[108]; };

static void check_peer(int fd, int pair) {
    struct { int32_t pid; uint32_t uid, gid; } peer;
    uint32_t size = sizeof(peer);
    CHECK(invoke5(GETOPT, fd, 1, 17, P(&peer), P(&size)) == 0 && size == sizeof(peer), 111);
    CHECK(peer.uid == (uint32_t)CALL(GETUID, 0, 0, 0) &&
          peer.gid == (uint32_t)CALL(GETGID, 0, 0, 0), 112);
    if (pair) CHECK(peer.pid == CALL(GETPID, 0, 0, 0), 113);
}

#if defined(__x86_64__)
typedef struct __attribute__((packed)) { uint32_t events; uint64_t data; } PairEvent;
#else
typedef struct { uint32_t events; uint64_t data; } PairEvent;
#endif

static void test_pair(void) {
    int pair[2];
    CHECK(invoke(PAIR, 1, 1, 0, P(pair)) == 0, 25);
    check_peer(pair[0], 1);
    long epoll = CALL(EPOLL_CREATE, 0, 0, 0);
    PairEvent event = {.events = 1, .data = 42};
    CHECK(epoll >= 0 && invoke(EPOLL_CTL, epoll, 1, pair[0], P(&event)) == 0, 140);
    long child = invoke(CLONE, 17, 0, 0, 0);
    CHECK(child >= 0, 141);
    if (!child) {
        CALL(CLOSE, pair[0], 0, 0);
        send_byte(pair[1], 'q');
        read_byte(pair[1]); // the parent kills this process while it holds the endpoint
        stop(142);
    }
    CALL(CLOSE, pair[1], 0, 0);
    CHECK(invoke5(EPOLL_WAIT, epoll, P(&event), 1, 3000, 0) == 1 && event.data == 42 &&
          (event.events & 1) != 0 && read_byte(pair[0]) == 'q', 26);
    CHECK(CALL(KILL, child, 9, 0) == 0, 143);
    // Observe closure before wait4 can perform any process cleanup on behalf of the caller.
    CHECK(invoke5(EPOLL_WAIT, epoll, P(&event), 1, 3000, 0) == 1 && (event.events & 16) != 0, 144);
    int status;
    CHECK(invoke(WAIT, child, P(&status), 0, 0) == child && (status & 127) == 9, 145);
}

__attribute__((used)) static _Noreturn void run(const uintptr_t *stack) {
    CHECK(stack[0] == 3, 21);
    const char *mode = (const void *)stack[2];
    const char *path = (const void *)stack[3];
    if (*mode == 'h') {
        // hold: the first process of a named instance (tests/elf-runtime/backends.py,
        // MacosInstance), until its standard input ends.
        char byte;
        while (CALL(READ, 0, P(&byte), 1) > 0) {}
        stop(0);
    }
    if (*mode == 'f') {
        long child = invoke(CLONE, 17, 0, 0, 0);
        CHECK(child >= 0, 22);
        if (child) stop(37);
        long own = CALL(GETPID, 0, 0, 0);
        CHECK(CALL(SETSID, 0, 0, 0) == own && CALL(GETSID, 0, 0, 0) == own &&
              CALL(GETPGID, 0, 0, 0) == own && CALL(SETSID, 0, 0, 0) == -1, 71);
        CHECK(read_byte(0) == 'r', 23);
        release_to(1);
        if (mode[1] == 'h') read_byte(0);
        stop(0);
    }
    if (*mode == 'u') {
        CHECK(CALL(UNLINK, -100, P(path), 0) == 0, 24);
        stop(0);
    }
    if (*mode == 'm' && (mode[1] == 'w' || mode[1] == 'r' || mode[1] == 'a')) {
        int writing = mode[1] == 'w';
        long file = invoke(OPEN, -100, P(path), writing ? 2 | 0100 | 0200 : 0, 0600);
        if (mode[1] == 'a') CHECK(file == -2, 146);
        else {
            CHECK(file >= 0, 147);
            if (writing) send_byte((int)file, 'm');
            else CHECK(read_byte((int)file) == 'm', 148);
        }
        stop(0);
    }
    if (*mode == 'p') {
        if (mode[1] == 'o') {
            test_poll();
            stop(0);
        }
        test_pair();
        stop(0);
    }
    if (*mode == 't') {
        test_pty();
        stop(0);
    }
    if (*mode == 'j') {
        test_job_control();
        test_pty_hangup();
        stop(0);
    }
    if (*mode == 's' && mode[1] == 'g') {
#if defined(__aarch64__)
        test_signal_return();
#endif
        stop(0);
    }

    struct UnixAddress address;
    address.family = 1;
    unsigned length = 0;
    do {
        CHECK(length < sizeof(address.path), 27);
        address.path[length] = path[length];
    } while (path[length++]);
    long sock = CALL(SOCKET, 1, 1 | 02000000, 0);
    CHECK(sock >= 0, 35);
    if (*mode == 's') {
        CHECK(CALL(BIND, sock, P(&address), 2 + length) == 0, 36);
        CHECK(CALL(CHMOD, -100, P(path), 0600) == 0, 128);
        struct UnixAddress name;
        uint32_t size = sizeof(name);
        CHECK(CALL(NAME, sock, P(&name), P(&size)) == 0 && name.family == 1 && size == 2 + length, 37);
        for (unsigned i = 0; i < length; ++i) CHECK(name.path[i] == path[i], 38);
        CHECK(CALL(LISTEN, sock, 2, 0) == 0, 39);
        const char ready[] = "ready\n";
        CHECK(CALL(WRITE, 1, P(ready), sizeof(ready) - 1) == sizeof(ready) - 1, 40);
        long connection = invoke(ACCEPT, sock, 0, 0, 0);
        CHECK(connection >= 0 && read_byte((int)connection) == 'p', 41);
        check_peer((int)connection, 0);
        if (mode[1] == 'r') rights((int)connection, 1);
        else release_to((int)connection);
    } else {
        long error = CALL(CONNECT, sock, P(&address), 2 + length);
        if (*mode == 'm') {
            CHECK(error == -2, 42);
            stop(0);
        }
        CHECK(*mode == 'c' && error == 0, 43);
        check_peer((int)sock, 0);
        send_byte((int)sock, 'p');
        if (mode[1] == 'r') {
            rights((int)sock, 0);
            stop(0);
        }
        char output[64];
        long size = CALL(READ, sock, P(output), sizeof(output));
        CHECK(size > 0 && CALL(WRITE, 1, P(output), size) == size, 44);
    }
    stop(0);
}

#if defined(__aarch64__)
__asm__(".text\n.global _start\n_start: mov x0, sp\nb run\n");
#else
__asm__(".text\n.global _start\n_start: mov %rsp, %rdi\ncall run\nud2\n");
#endif
