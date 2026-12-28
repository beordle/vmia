// What a Darwin arm64 program finds when a signal handler runs as its system call returns: the
// handler's frame holds what the call returned in Darwin's form (x0, x1 and the carry flag), and the
// program finds the same once the handler has returned. A program of tests/linux/macho_static.py's, as
// darwin_calls.c, which says how it is built and run; there is no native run of it on Linux.
// Each signal is pending, or raised by the call itself, when the call returns, so nothing here
// depends on timing but the restarted read, which is right whenever the signal comes.

typedef unsigned long u64;
typedef unsigned int u32;

typedef struct {
    u64 value, second;
    u64 failed;
} Result;

// `carry` is the carry flag as the call finds it.
static Result call_with(u64 carry, long number, u64 a, u64 b, u64 c, u64 d) {
    register u64 x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d;
    register long x16 __asm__("x16") = number;
    u64 failed = carry;
    __asm__ volatile("cmp %0, #1\n svc #0x80\n cset %0, cs" : "+r"(failed), "+r"(x0), "+r"(x1), "+r"(x16)
                     : "r"(x2), "r"(x3) : "x17", "cc", "memory");
    return (Result){x0, x1, failed};
}
#define CALL(number, a, b, c) call_with(0, number, (u64)(a), (u64)(b), (u64)(c), 0)

enum { EXIT = 1, FORK = 2, READ = 3, WRITE = 4, CLOSE = 6, WAIT4 = 7, GETPID = 20, KILL = 37, PIPE = 42, SIGACTION = 46,
       SIGPROCMASK = 48, SIGSUSPEND = 111, POLL = 230 };
enum { SIGPIPE = 13, SIGUSR1 = 30, SA_RESTART = 2, SA_SIGINFO = 0x40, SIG_BLOCK = 1, SIG_SETMASK = 3 };
enum { EINTR = 4, EPIPE = 32 }; // Darwin's
enum { CARRY = 1 << 29 };

static void say(const char *text) {
    u64 size = 0;
    while (text[size]) ++size;
    CALL(WRITE, 1, text, size);
}

static int failures;
static void check(int good, const char *what) {
    if (good) return;
    ++failures;
    say("wrong: ");
    say(what);
    say("\n");
}

// Darwin's ucontext_t and the machine context it points to, as far as they are read here.
typedef struct {
    int on_stack;
    u32 mask;
    u64 stack[3], link, machine_size;
    struct Machine {
        u64 fault[2], x[29], fp, lr, sp, pc;
        u32 cpsr;
    } *machine;
} Context;

__asm__(".globl trampoline\ntrampoline:\n mov x19, x4\n mov x20, x1\n mov x8, x0\n mov w0, w2\n mov x1, x3\n"
        " mov x2, x4\n blr x8\n mov x0, x19\n mov x1, x20\n mov x16, #184\n svc #0x80\n brk #1\n");
extern char trampoline[];

static volatile int handled, wake = -1;
static volatile u64 frame_x0, frame_x1, frame_carry;

static void handler(int signal, void *info, Context *context) {
    (void)info;
    handled = signal;
    frame_x0 = context->machine->x[0];
    frame_x1 = context->machine->x[1];
    frame_carry = context->machine->cpsr & CARRY;
    if (wake >= 0) CALL(WRITE, wake, "w", 1);
}

// The address as the code computes it: the image slides, and nothing relocates its data.
static u64 address(const void *p) {
    __asm__("" : "+r"(p));
    return (u64)p;
}

static void catch(int signal, u32 flags) {
    struct { u64 handler, trampoline; u32 mask, flags; } action = {address((void *)handler), address(trampoline), 0,
                                                                  SA_SIGINFO | flags};
    check(!CALL(SIGACTION, signal, &action, 0).failed, "sigaction");
}

static void failed_as(Result r, u64 error, const char *what, const char *frame) {
    check(r.failed && r.value == error, what);
    check(frame_carry && frame_x0 == error, frame);
}

static void pipe(int ends[2]) {
    Result r = CALL(PIPE, 0, 0, 0);
    check(!r.failed && r.second > r.value, "pipe");
    ends[0] = (int)r.value;
    ends[1] = (int)r.second;
}

void run(void) {
    const u64 self = CALL(GETPID, 0, 0, 0).value;
    const u32 usr1 = 1u << (SIGUSR1 - 1), none = 0;
    int ends[2];

    // A call that fails and raises a signal of its own.
    catch(SIGPIPE, SA_RESTART);
    pipe(ends);
    CALL(CLOSE, ends[0], 0, 0);
    Result r = CALL(WRITE, ends[1], "x", 1);
    check(handled == SIGPIPE, "the handler of a broken pipe's signal");
    failed_as(r, EPIPE, "write to a broken pipe after its handler: EPIPE",
              "write to a broken pipe in the handler's frame: EPIPE");
    CALL(CLOSE, ends[1], 0, 0);

    // A call that succeeds with the carry flag set before it, and a second argument in x1.
    handled = 0;
    catch(SIGUSR1, 0);
    r = call_with(1, KILL, self, SIGUSR1, 1, 0);
    check(handled == SIGUSR1, "the handler of kill's signal");
    check(!r.failed && !r.value && !r.second, "kill of itself after its handler: 0");
    check(!frame_carry && !frame_x0 && !frame_x1, "kill of itself in the handler's frame: 0");

    // A call that a signal interrupts: EINTR.
    handled = 0;
    check(!CALL(SIGPROCMASK, SIG_BLOCK, &usr1, 0).failed, "sigprocmask");
    check(!CALL(KILL, self, SIGUSR1, 1).failed && !handled, "kill of a blocked signal");
    r = CALL(SIGSUSPEND, 0, 0, 0);
    check(handled == SIGUSR1, "the handler of sigsuspend's signal");
    failed_as(r, EINTR, "sigsuspend after its handler: EINTR", "sigsuspend in the handler's frame: EINTR");
    check(!CALL(SIGPROCMASK, SIG_SETMASK, &none, 0).failed, "sigprocmask");

    // A read that SA_RESTART starts again: the handler gives it its byte.
    catch(SIGUSR1, SA_RESTART);
    pipe(ends);
    wake = ends[1];
    Result child = CALL(FORK, 0, 0, 0);
    check(!child.failed, "fork");
    if (child.second) {
        CALL(POLL, 0, 0, 100); // milliseconds, for the read to wait
        CALL(KILL, self, SIGUSR1, 1);
        CALL(EXIT, 0, 0, 0);
    }
    char byte = 0;
    r = CALL(READ, ends[0], &byte, 1);
    check(!r.failed && r.value == 1 && byte == 'w', "a read started again after its handler (SA_RESTART)");
    CALL(WAIT4, child.value, 0, 0);

    say(failures ? "darwin-signal: failed\n" : "darwin-signal: ok\n");
    CALL(EXIT, failures ? 1 : 0, 0, 0);
}

__asm__(".globl _start\n_start:\n b run\n");
