// A Darwin arm64 program without libSystem or dyld, for a host that is not macOS: tests/linux/
// macho_static.py makes a Mach-O file of it. It makes XNU's calls itself (number in x16, SVC #0x80,
// carry set for an error) and says what does not answer as macOS does (tests/linux/aarch64.sh).
// With an argument, it is the program it execs.

typedef unsigned long u64;
typedef unsigned int u32;

typedef struct {
    long value, second;
    int failed;
} Result;

static Result call6(long number, u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
    register u64 x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d;
    register u64 x4 __asm__("x4") = e, x5 __asm__("x5") = f;
    register long x16 __asm__("x16") = number;
    u64 failed;
    __asm__ volatile("svc #0x80\n cset %0, cs" : "=r"(failed), "+r"(x0), "+r"(x1), "+r"(x16)
                     : "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "x17", "cc", "memory");
    return (Result){(long)x0, (long)x1, (int)failed};
}
#define CALL(number, a, b, c, d) call6(number, (u64)(a), (u64)(b), (u64)(c), (u64)(d), 0, 0)

// A Mach trap of seven arguments, the task the first of them; what it answers.
static u32 trap(long number, u64 b, u64 c, u64 d, u64 e, u64 f, u64 g) {
    register u64 x0 __asm__("x0") = 0x103, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d;
    register u64 x4 __asm__("x4") = e, x5 __asm__("x5") = f, x6 __asm__("x6") = g;
    register long x16 __asm__("x16") = number;
    __asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1), "+r"(x16)
                     : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6) : "x17", "cc", "memory");
    return (u32)x0;
}

enum { EXIT = 1, FORK = 2, WRITE = 4, OPEN = 5, CLOSE = 6, WAIT4 = 7, UNLINK = 10, EXECVE = 59, FSTAT64 = 339,
       BSDTHREAD_CREATE = 360, BSDTHREAD_TERMINATE = 361, BSDTHREAD_REGISTER = 366, FSGETPATH = 427, OPENAT = 463 };
enum { DARWIN_ENOENT = 2, DARWIN_O_CREAT_TRUNC_RDWR = 0x602 };

static u64 length(const char *text) {
    u64 size = 0;
    while (text[size]) ++size;
    return size;
}

static int same(const char *a, const char *b) {
    while (*a && *a == *b) ++a, ++b;
    return *a == *b;
}

static void say(const char *text) { CALL(WRITE, 1, text, length(text), 0); }

static int failures;
static void check(int good, const char *what) {
    if (good) return;
    ++failures;
    say("wrong: ");
    say(what);
    say("\n");
}

// Pointer authentication, which a guest of a host other than Apple's gets without the CPU's keys.
static int authentication(void) {
    u64 pointer = (u64)&failures, signed_pointer = pointer, plain;
    __asm__ volatile("pacda %0, %1\n autda %0, %1" : "+r"(signed_pointer) : "r"(1234ul));
    __asm__ volatile("mov x30, %1\n paciasp\n autiasp\n mov %0, x30" : "=r"(plain) : "r"(pointer) : "x30");
    int called = 0;
    __asm__ volatile("adr x9, 1f\n paciza x9\n blraaz x9\n b 2f\n 1: mov %w0, #1\n ret\n 2:" : "+r"(called) : : "x9", "x30");
    return signed_pointer == pointer && plain == pointer && called;
}

static volatile int thread_ran;
static volatile u64 thread_argument;
static void port_thread(void);
static void waiting_thread(u64 timeout);
void thread_main(u64 pthread, u32 port, u64 function, u64 argument) {
    (void)pthread, (void)port;
    if (function == 1) port_thread();
    if (function == 2) waiting_thread(argument);
    thread_argument = argument;
    __atomic_store_n(&thread_ran, 1, __ATOMIC_RELEASE);
    for (;;) __asm__ volatile("yield");
}
void no_worker(void) { for (;;) __asm__ volatile("yield"); }

// A thread's special reply port goes with it, whatever knows of the port: here a port-destroyed
// notification of another port is to come to it, for which it is a channel of the instance that the
// process polls. The process's other names are found afterwards as before, and a poll comes to an end.
enum { PORT_CONSTRUCT = -24, SPECIAL_REPLY_PORT = -50, PORT_ATTRIBUTES = -40, REQUEST_NOTIFICATION = -77,
       NOTIFY_PORT_DESTROYED = 0105, MAKE_SEND_ONCE = 21, RECEIVE_STATUS = 2, PORTS = 6000 };
static u32 port_names[PORTS], reply_port, notification;

static void port_thread(void) {
    u32 previous;
    reply_port = trap(SPECIAL_REPLY_PORT, 0, 0, 0, 0, 0, 0);
    notification = trap(REQUEST_NOTIFICATION, port_names[0], NOTIFY_PORT_DESTROYED, 0, reply_port, MAKE_SEND_ONCE,
                        (u64)&previous);
    __atomic_store_n(&thread_ran, 2, __ATOMIC_RELEASE);
    CALL(BSDTHREAD_TERMINATE, 0, 0, 0, 0);
}

static int port_there(u32 name) {
    u32 status[16], count = 16;
    return trap(PORT_ATTRIBUTES, name, RECEIVE_STATUS, (u64)status, (u64)&count, 0, 0) == 0;
}

static struct {
    u64 version;
    u64 fields[16];
} registration;
static _Alignas(16384) unsigned char thread_memory[4 * 16384], port_thread_memory[4 * 16384];
static _Alignas(16) unsigned char status_buffer[256];

// ulock: the waiters of a word, with a timeout and without, are of one queue, so that one wake wakes
// one of them.
enum { ULOCK_WAIT = 515, ULOCK_WAKE = 516, ULOCK_WAIT2 = 544, COMPARE_AND_WAIT = 1,
       DARWIN_ETIMEDOUT = 60, SECOND = 1000000, WAITERS = 2 };
static u32 ulock_word = 1, never_woken = 7;
static volatile int woken, wait_failed;
static _Alignas(16384) unsigned char waiting_memory[WAITERS][4 * 16384];

static void waiting_thread(u64 timeout) {
    if (CALL(ULOCK_WAIT, COMPARE_AND_WAIT, &ulock_word, 1, timeout).failed) wait_failed = 1;
    __atomic_add_fetch(&woken, 1, __ATOMIC_SEQ_CST);
    CALL(BSDTHREAD_TERMINATE, 0, 0, 0, 0);
}

static Result nap(void) { return CALL(ULOCK_WAIT, COMPARE_AND_WAIT, &never_woken, 7, SECOND / 5); }

static void ulocks(void) {
    Result none = CALL(ULOCK_WAKE, COMPARE_AND_WAIT, &never_woken, 0, 0);
    check(none.failed && none.value == DARWIN_ENOENT, "ulock_wake of no waiter");
    Result late = nap();
    check(late.failed && late.value == DARWIN_ETIMEDOUT, "ulock_wait's timeout");
    late = CALL(ULOCK_WAIT2, COMPARE_AND_WAIT, &never_woken, 7, 1000000);
    check(late.failed && late.value == DARWIN_ETIMEDOUT, "ulock_wait2's timeout");
    check(!CALL(ULOCK_WAIT, COMPARE_AND_WAIT, &never_woken, 8, 0).failed, "ulock_wait of another value");
    for (int i = 0; i < WAITERS; ++i) {
        u64 pthread = (u64)waiting_memory[i] + 3 * 16384;
        check(!call6(BSDTHREAD_CREATE, 2, i ? 60 * SECOND : 0, pthread, pthread, 0x01000000, 0).failed,
              "bsdthread_create of a waiter");
    }
    nap(); // both sleep by now, or the wake below finds the one that does
    for (int i = 1; i <= WAITERS; ++i) {
        while (CALL(ULOCK_WAKE, COMPARE_AND_WAIT, &ulock_word, 0, 0).failed) __asm__ volatile("yield");
        while (__atomic_load_n(&woken, __ATOMIC_ACQUIRE) < i) __asm__ volatile("yield");
        nap();
        check(__atomic_load_n(&woken, __ATOMIC_ACQUIRE) == i, "one ulock_wake wakes one waiter");
    }
    check(!wait_failed, "a woken ulock_wait");
}

static void threads(void) {
    enum { PTHREAD_BYTES = 8192, CUSTOM = 0x01000000 };
    registration.version = sizeof(registration);
    Result made = call6(BSDTHREAD_REGISTER, (u64)thread_main, (u64)no_worker, PTHREAD_BYTES, (u64)&registration,
                        sizeof(registration), 0);
    check(!made.failed, "bsdthread_register");
    u64 pthread = (u64)thread_memory + 3 * 16384;
    made = call6(BSDTHREAD_CREATE, 0, 42, pthread, pthread, CUSTOM, 0);
    check(!made.failed && (u64)made.value == pthread, "bsdthread_create");
    if (made.failed) return;
    while (!__atomic_load_n(&thread_ran, __ATOMIC_ACQUIRE)) __asm__ volatile("yield");
    check(thread_argument == 42, "the new thread's argument");
    ulocks();

    static const u32 options[6];
    int there = 1;
    for (int i = 0; i < PORTS; ++i)
        there &= trap(PORT_CONSTRUCT, (u64)options, 0, (u64)&port_names[i], 0, 0, 0) == 0 && port_there(port_names[i]);
    check(there, "mach_port_construct");
    pthread = (u64)port_thread_memory + 3 * 16384;
    made = call6(BSDTHREAD_CREATE, 1, 0, pthread, pthread, CUSTOM, 0);
    check(!made.failed, "a second bsdthread_create");
    if (made.failed) return;
    while (__atomic_load_n(&thread_ran, __ATOMIC_ACQUIRE) != 2) __asm__ volatile("yield");
    check(reply_port && !notification, "a notification to a special reply port");
    while (port_there(reply_port)) __asm__ volatile("yield");
    u32 previous;
    check(!trap(REQUEST_NOTIFICATION, port_names[1], NOTIFY_PORT_DESTROYED, 0, port_names[2], MAKE_SEND_ONCE,
                (u64)&previous), "a notification after the thread");
    for (int i = 0; i < PORTS; ++i) there &= port_there(port_names[i]);
    check(there, "the ports there are after a thread's went with it");
}

void run(long argc, char **argv) {
    if (argc > 1) {
        say("exec: ");
        say(argv[1]);
        say("\n");
        CALL(EXIT, 9, 0, 0, 0);
    }
    const char *commpage = (const char *)0xfffffc000ul;
    check(commpage[0] == 'c' && commpage[9] == '6' && ((const char *)0xfffff4000ul)[0] == 'c', "the commpages");
    check(authentication(), "pointer authentication");

    Result missing = CALL(OPEN, "/no such file", 0, 0, 0);
    check(missing.failed && missing.value == DARWIN_ENOENT, "open of what is not there");

    static const char path[] = "/tmp/darwin-calls";
    Result file = CALL(OPEN, path, DARWIN_O_CREAT_TRUNC_RDWR, 0600, 0);
    check(!file.failed, "open");
    check(!CALL(FSTAT64, file.value, status_buffer, 0, 0).failed, "fstat64");
    u64 number = *(u64 *)(status_buffer + 8);
    char found[1024];
    u32 fsid[2] = {0, 0};
    Result size = CALL(FSGETPATH, found, sizeof(found), fsid, number);
    check(!size.failed && size.value == sizeof(path) && same(found, path), "fsgetpath");
    CALL(CLOSE, file.value, 0, 0, 0);
    CALL(UNLINK, path, 0, 0, 0);

    // By a path relative to a directory's descriptor: the answer is absolute all the same.
    static const char relative[] = "/tmp/darwin-calls-at";
    Result directory = CALL(OPEN, "/tmp", 0, 0, 0);
    file = CALL(OPENAT, directory.value, relative + sizeof("/tmp"), DARWIN_O_CREAT_TRUNC_RDWR, 0600);
    check(!directory.failed && !file.failed, "openat");
    check(!CALL(FSTAT64, file.value, status_buffer, 0, 0).failed, "fstat64 after openat");
    size = CALL(FSGETPATH, found, sizeof(found), fsid, *(u64 *)(status_buffer + 8));
    check(!size.failed && size.value == sizeof(relative) && same(found, relative), "fsgetpath after openat");
    CALL(CLOSE, file.value, 0, 0, 0);
    CALL(CLOSE, directory.value, 0, 0, 0);
    CALL(UNLINK, relative, 0, 0, 0);

    for (int i = 0; i < 3; ++i) {
        Result child = CALL(FORK, 0, 0, 0, 0);
        check(!child.failed, "fork");
        if (child.second) {
            char *const arguments[] = {argv[0], "a new program", 0};
            if (i) CALL(EXECVE, argv[0], arguments, 0, 0);
            CALL(EXIT, 7, 0, 0, 0);
        }
        int status = 0;
        Result ended = CALL(WAIT4, child.value, &status, 0, 0);
        check(!ended.failed && ended.value == child.value && status == (i ? 9 : 7) << 8, "wait4");
    }
    threads();
    say(failures ? "darwin-calls: failed\n" : "darwin-calls: ok\n");
    CALL(EXIT, failures ? 1 : 0, 0, 0, 0);
}

__asm__(".globl _start\n_start:\n ldr x0, [sp]\n add x1, sp, #8\n b run\n");
