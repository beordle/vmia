// Translations the processes of an instance share (runtime/refactor/27-shared-translations.md):
// the engine's shared banks and its index of them (runtime/engine/shadow/x86_64.c, "Shared
// translations"). Built against the host's C library and dynamic linker, with libshare_a.so and
// libshare_b.so next to it: the same source with another value, so that the two are the same size.
//
//   share adopt          runs `share work` twice, one after the other: the second process finds
//                        the first one's translations (run.sh checks the engine's statistics)
//   share hazard [strict] runs `share order ab` and `share order ba` at once: each loads the two
//                        libraries in its order, so that one's address holds the other's code in
//                        the other process (strict: it must, as in the worker's layout), and calls
//                        through a function pointer from shared code
//   share patch [strict] runs `share sibling` and `share patcher` at once: the patcher makes the
//                        library's code writable and patches it while a thread of it keeps calling
//                        it (paused outside it for the change; it leaves sharing, and runs the new
//                        code); the sibling runs the library all
//                        along and sees its own code only. With `strict` (the worker's layout), the
//                        patcher has the library where the sibling has it, so that it shares the
//                        sibling's translations (run.sh checks that it adopted blocks, and left
//                        sharing)
//   share reload         the same with a patcher that unloads the library while a thread waits and
//                        loads the other one where it was
//   share fixed          the same with a patcher that maps a page of its own over the page of the
//                        library's code that share_value is on (MAP_FIXED, a part of the library's
//                        code), with share_value changed there
//   share rejoin         patches the library as the patcher does (leaving sharing), then runs itself
//                        anew (execve), where it shares again and patches again (run.sh checks that
//                        it left sharing twice)
//   share forkspace      forks right after it translated code, and both processes then translate
//                        code of their own at once, each into its own part of the shared banks
//   share fault          runs `share fault-warm`, which calls a function of the program through
//                        another, then `share fault-run`, which calls it from there again with a null
//                        pointer: the second process reaches the faulting block by the link the first
//                        one made, never looked up by itself, and its SIGSEGV handler must see the
//                        faulting instruction's address
//   share linked         runs `share linked-warm`, whose thread loops in a function of the program
//                        it calls from another until told to stop, then `share linked-run`, whose
//                        thread does the same, reaching the loop only by the links the first process
//                        made (it never looks it up), while its main thread changes the loop's page
//                        (mprotect): the process leaves sharing, and must stop the thread in a
//                        shared block it has no record of (run.sh and wine_share.sh check that it
//                        left, and found the block through the index)
//
// Each prints PASSED, or why not, and exits 0 when it passed. The program runs itself by the path
// /proc/self/exe names, or by SHARE_SELF's where that is not one the guest can run (the Windows
// worker names the host's file there: runtime/tools/wine_share.sh).

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#ifdef LIBRARY_VALUE
// The library: share_value() is LIBRARY_VALUE through a few calls inside the library, so that its
// translations link to each other. Its code spans several pages (share fixed replaces one).
__attribute__((used)) static void share_padding(void) { __asm__ volatile(".fill 8192, 1, 0x90"); }
__attribute__((noinline)) int share_step(int x) { return x * 3 + LIBRARY_VALUE; }
__attribute__((noinline)) int share_value(int x) { return share_step(x) - x * 3; }
#else

static char self[PATH_MAX];
static char directory[PATH_MAX];

static int fail(const char *what) {
    printf("FAILED: %s (%s)\n", what, strerror(errno));
    fflush(stdout);
    return 1;
}

// Starts `self mode argument` with its stdout on a pipe (*out) and its stdin on another (*in, or
// none). Its pid.
static pid_t start(const char *mode, const char *argument, FILE **out, int *in) {
    int output[2], input[2] = {-1, -1};
    if (pipe(output) || (in && pipe(input))) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (!pid) {
        dup2(output[1], 1);
        if (in) dup2(input[0], 0);
        close(output[0]);
        close(output[1]);
        if (in) close(input[0]), close(input[1]);
        execl(self, self, mode, argument, (char *)NULL);
        _exit(127);
    }
    close(output[1]);
    *out = fdopen(output[0], "r");
    if (in) {
        close(input[0]);
        *in = input[1];
    }
    return pid;
}

// Waits for `pid` and reads its last line into `line`: 0 when it exited 0.
static int finish(pid_t pid, FILE *out, char *line, size_t size) {
    line[0] = 0;
    char buffer[512];
    while (out && fgets(buffer, sizeof(buffer), out)) snprintf(line, size, "%s", buffer);
    if (out) fclose(out);
    int status;
    if (waitpid(pid, &status, 0) != pid) return -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static void *load(const char *name) {
    char path[PATH_MAX + 32];
    snprintf(path, sizeof(path), "%s/%s", directory, name);
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}

// ---- adopt ----

static int compare(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

static int work(void) {
    int values[512];
    for (int i = 0; i < 512; ++i) values[i] = (i * 7919) % 512;
    qsort(values, 512, sizeof(values[0]), compare);
    char text[64];
    snprintf(text, sizeof(text), "%d %.3f", values[511], strtod("2.5", NULL));
    if (strcmp(text, "511 2.500")) return fail("work");
    printf("worked\n");
    return 0;
}

static int adopt(void) {
    for (int round = 0; round < 2; ++round) {
        FILE *out;
        char line[256];
        pid_t pid = start("work", NULL, &out, NULL);
        if (pid < 0 || finish(pid, out, line, sizeof(line)) || strcmp(line, "worked\n")) return fail("a worker");
    }
    printf("PASSED\n");
    return 0;
}

// ---- hazard ----

// Calls f through a pointer from the program's code, which is shared, many times.
__attribute__((noinline)) static long call_many(int (*volatile f)(int), long times) {
    long sum = 0;
    for (long i = 0; i < times; ++i) sum += f((int)i);
    return sum;
}

static int order(const char *which) {
    void *first = load(which[0] == 'a' ? "libshare_a.so" : "libshare_b.so");
    void *second = load(which[0] == 'a' ? "libshare_b.so" : "libshare_a.so");
    if (!first || !second) return fail(dlerror());
    int (*value_a)(int) = dlsym(which[0] == 'a' ? first : second, "share_value");
    int (*value_b)(int) = dlsym(which[0] == 'a' ? second : first, "share_value");
    if (!value_a || !value_b) return fail("dlsym");
    for (int round = 0; round < 50; ++round) {
        long times = 20000;
        if (call_many(value_a, times) != 1 * times || call_many(value_b, times) != 2 * times) {
            printf("FAILED: %s called the wrong code in round %d\n", which, round);
            return 1;
        }
    }
    printf("%p %p\n", (void *)value_a, (void *)value_b);
    return 0;
}

static int hazard(int strict) {
    FILE *out_ab, *out_ba;
    char line_ab[256], line_ba[256];
    pid_t ab = start("order", "ab", &out_ab, NULL), ba = start("order", "ba", &out_ba, NULL);
    if (ab < 0 || ba < 0) return fail("start");
    int failed = finish(ab, out_ab, line_ab, sizeof(line_ab)) | finish(ba, out_ba, line_ba, sizeof(line_ba));
    void *a_ab, *b_ab, *a_ba, *b_ba;
    if (failed || sscanf(line_ab, "%p %p", &a_ab, &b_ab) != 2 || sscanf(line_ba, "%p %p", &a_ba, &b_ba) != 2) {
        printf("FAILED: %s%s", line_ab, line_ba);
        return 1;
    }
    // Each library was where the other is in the other process: the same address, other code. The
    // worker's layout is the same in every process (strict); the host's is not.
    if (strict && (a_ab != b_ba || b_ab != a_ba)) {
        printf("FAILED: the libraries did not swap places (%p %p, %p %p)\n", a_ab, b_ab, a_ba, b_ba);
        return 1;
    }
    printf("PASSED\n");
    return 0;
}

// ---- patch, reload ----

static int (*volatile current)(int);
static volatile int seen, stop;
static volatile long calls;

static void *caller(void *unused) {
    (void)unused;
    while (!stop) {
        int (*f)(int) = current;
        if (f) {
            seen = f(1);
            ++calls;
        }
    }
    return NULL;
}

static void wait_calls(long more) {
    long until = calls + more;
    while (calls < until) usleep(1000);
}

// Waits until the thread saw `value`: 0, or -1 after ten seconds.
static int wait_seen(int value) {
    for (int i = 0; i < 10000; ++i) {
        if (seen == value) return 0;
        usleep(1000);
    }
    return -1;
}

// Waits until the thread is in none of the library's code (current is NULL): its calls stopped.
static void quiesce(void) {
    current = NULL;
    for (long was = -1; was != calls;) {
        was = calls;
        usleep(20000);
    }
}

// Loads libshare_a.so, runs it on a thread and changes it meanwhile `how` (patch, reload, fixed); the
// thread must then run the code as changed. share_value's address in *where.
static int change_library(const char *how, void **where) {
    void *library = load("libshare_a.so");
    if (!library) return fail(dlerror());
    current = dlsym(library, "share_value");
    *where = (void *)(uintptr_t)current;
    stop = 0;
    pthread_t thread;
    if (pthread_create(&thread, NULL, caller, NULL)) return fail("pthread_create");
    wait_calls(100000);
    if (seen != 1) return fail("the library's value");
    if (!strcmp(how, "patch")) {
        // mov eax, 7; ret, at the start of share_value, once the thread is out of the library: these
        // bytes cover several of the old instructions, and a thread between two of them as they
        // change would run neither function (natively too: a torn ret, after the push it skips).
        // The thread's loop runs on, and calls it again as changed.
        static const unsigned char code[] = {0xb8, 7, 0, 0, 0, 0xc3};
        int (*value)(int) = current;
        uintptr_t start = (uintptr_t)value, page = start & ~(uintptr_t)4095;
        size_t size = ((start + sizeof(code) + 4095) & ~(uintptr_t)4095) - page;
        quiesce();
        if (mprotect((void *)page, size, PROT_READ | PROT_WRITE | PROT_EXEC)) return fail("mprotect");
        memcpy((void *)start, code, sizeof(code));
        if (mprotect((void *)page, size, PROT_READ | PROT_EXEC)) return fail("mprotect");
        current = value;
        if (wait_seen(7)) return fail("the thread never ran the patched code");
    } else if (!strcmp(how, "fixed")) {
        // A page of its own over the library's page that share_value is on, with mov eax, 9; ret
        // there, once the thread is out of the library.
        static const unsigned char code[] = {0xb8, 9, 0, 0, 0, 0xc3};
        int (*value)(int) = current;
        uintptr_t start = (uintptr_t)value, page = start & ~(uintptr_t)4095;
        if (start + sizeof(code) > page + 4096) return fail("share_value at the end of a page");
        static unsigned char copy[4096];
        memcpy(copy, (const void *)page, sizeof(copy));
        memcpy(copy + (start - page), code, sizeof(code));
        quiesce();
        void *mapped = mmap((void *)page, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (mapped != (void *)page) return fail("mmap");
        memcpy(mapped, copy, sizeof(copy));
        if (mprotect(mapped, 4096, PROT_READ | PROT_EXEC)) return fail("mprotect");
        current = value;
        if (wait_seen(9)) return fail("the thread never ran the new page");
    } else {
        // The other library where this one was, with the thread waiting meanwhile.
        quiesce();
        void *was = (void *)(uintptr_t)dlsym(library, "share_value");
        if (dlclose(library)) return fail("dlclose");
        void *other = load("libshare_b.so");
        if (!other) return fail(dlerror());
        int (*value)(int) = dlsym(other, "share_value");
        if ((void *)(uintptr_t)value != was) printf("note: the other library is elsewhere\n");
        current = value;
        if (wait_seen(2)) return fail("the thread never ran the other library");
    }
    wait_calls(100000);
    stop = 1;
    pthread_join(thread, NULL);
    return 0;
}

// `how@ADDRESS`: changes the library as change_library does, which must be at ADDRESS, the
// sibling's, unless that is 0.
static int patcher(const char *argument) {
    char how[16];
    void *sibling_has, *where;
    if (sscanf(argument, "%15[a-z]@%p", how, &sibling_has) != 2) return fail("the patcher's argument");
    int error = change_library(how, &where);
    if (error) return error;
    if (sibling_has && where != sibling_has) {
        printf("FAILED: the library is at %p, the sibling's at %p\n", where, sibling_has);
        return 1;
    }
    printf("patched %s\n", how);
    return 0;
}

// `first`: patches the library, and runs itself again, `second`, which does the same.
static int rejoin(const char *stage) {
    void *where;
    int error = change_library("patch", &where);
    if (error) return error;
    if (strcmp(stage, "second")) {
        execl(self, self, "rejoin", "second", (char *)NULL);
        return fail("execl");
    }
    printf("PASSED\n");
    return 0;
}

static int sibling(void) {
    void *library = load("libshare_a.so");
    if (!library) return fail(dlerror());
    int (*value)(int) = dlsym(library, "share_value");
    // Its translations, in the index before the patcher starts.
    for (int i = 0; i < 10000; ++i)
        if (value(i) != 1) return fail("the sibling's value");
    printf("ready %p\n", (void *)(uintptr_t)value);
    fflush(stdout);
    // Until the parent closes stdin: the library's own code, all along.
    long rounds = 0;
    for (;;) {
        for (int i = 0; i < 10000; ++i)
            if (value(i) != 1) {
                printf("FAILED: the sibling ran other code\n");
                return 1;
            }
        ++rounds;
        struct timeval none = {0, 0};
        fd_set input;
        FD_ZERO(&input);
        FD_SET(0, &input);
        if (select(1, &input, NULL, NULL, &none) > 0) break;
    }
    printf("sibling %ld\n", rounds);
    return 0;
}

static int patch(const char *how, int strict) {
    FILE *out_sibling, *out_patcher;
    int in;
    char line_sibling[256], line_patcher[256], ready[64], argument[64];
    void *address;
    pid_t sib = start("sibling", NULL, &out_sibling, &in);
    if (sib < 0 || !fgets(ready, sizeof(ready), out_sibling) || sscanf(ready, "ready %p", &address) != 1)
        return fail("the sibling");
    snprintf(argument, sizeof(argument), "%s@%p", how, strict ? address : NULL);
    pid_t pat = start("patcher", argument, &out_patcher, NULL);
    if (pat < 0) return fail("the patcher");
    int failed = finish(pat, out_patcher, line_patcher, sizeof(line_patcher));
    close(in);
    failed |= finish(sib, out_sibling, line_sibling, sizeof(line_sibling));
    if (failed || strncmp(line_patcher, "patched", 7) || strncmp(line_sibling, "sibling", 7)) {
        printf("FAILED: %s%s", line_patcher, line_sibling);
        return 1;
    }
    printf("PASSED\n");
    return 0;
}

// ---- forkspace ----

// Functions no process ran before: each a block or two of code to translate, and what it returns
// computed again where it is called, by other code.
#define FORMULA_F(n, x) ((x) * ((n) + 3) + (n) * 7 - ((x) >> ((n) % 5)))
#define FORMULA_G(n, x) ((x) * ((n) + 5) - (n) * 11 + ((x) >> ((n) % 3 + 1)))
#define DEFINE(n)                                                                                    \
    __attribute__((noinline)) static long f##n(long x) { return FORMULA_F(n, x); }                 \
    __attribute__((noinline)) static long g##n(long x) { return FORMULA_G(n, x); }
#define EIGHT(X, a) X(a##0) X(a##1) X(a##2) X(a##3) X(a##4) X(a##5) X(a##6) X(a##7)
#define SIXTY_FOUR(X) EIGHT(X, 1) EIGHT(X, 2) EIGHT(X, 3) EIGHT(X, 4) EIGHT(X, 5) EIGHT(X, 6) EIGHT(X, 7) EIGHT(X, 8)
SIXTY_FOUR(DEFINE)
#define CHECK_F(n) failed |= f##n(x) != FORMULA_F(n, x);
#define CHECK_G(n) failed |= g##n(x) != FORMULA_G(n, x);

__attribute__((noinline)) static int check_f(long x) {
    int failed = 0;
    SIXTY_FOUR(CHECK_F)
    return failed;
}

__attribute__((noinline)) static int check_g(long x) {
    int failed = 0;
    SIXTY_FOUR(CHECK_G)
    return failed;
}

static int forkspace(void) {
    if (work()) return 1; // the thread translated code (and has a code space of the shared banks)
    pid_t child = fork();
    if (child < 0) return fail("fork");
    int failed = 0;
    // Each its own functions first, at once, then the other's.
    for (long x = 1; x < 2000; x += 7) failed |= child ? check_g(x) || check_f(x) : check_f(x) || check_g(x);
    if (!child) _exit(failed);
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) || failed) {
        printf("FAILED: a process ran code it did not translate\n");
        return 1;
    }
    printf("PASSED\n");
    return 0;
}

// ---- fault ----

// Reads *p: the read's address is share_fault_insn.
__attribute__((noinline)) int share_read(const int *p) {
    int value;
    __asm__ volatile(".globl share_fault_insn\nshare_fault_insn: movl (%1), %0" : "=r"(value) : "r"(p) : "memory");
    return value + 1;
}

// Calls share_read with a direct call, whose link the first process makes.
__attribute__((noinline)) int share_through(const int *p) { return share_read(p) * 2; }

extern const char share_fault_insn[];
static sigjmp_buf back;
static volatile uintptr_t fault_rip, fault_address;

static void on_segv(int signal, siginfo_t *info, void *context) {
    (void)signal;
    fault_rip = (uintptr_t)((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP];
    fault_address = (uintptr_t)info->si_addr;
    siglongjmp(back, 1);
}

static int fault_warm(void) {
    int x = 20;
    long sum = 0;
    for (int i = 0; i < 1000; ++i) sum += share_through(&x);
    printf(sum == 42000 ? "warm\n" : "FAILED: warm\n");
    return sum == 42000 ? 0 : 1;
}

static int fault_run(void) {
    struct sigaction action = {.sa_sigaction = on_segv, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, NULL)) return fail("sigaction");
    if (!sigsetjmp(back, 1)) {
        share_through(NULL);
        return fail("no fault");
    }
    if (fault_rip != (uintptr_t)share_fault_insn || fault_address != 0) {
        printf("FAILED: the fault was at %#lx (address %#lx), not at %p\n", (unsigned long)fault_rip,
               (unsigned long)fault_address, (const void *)share_fault_insn);
        return 1;
    }
    printf("faulted\n");
    return 0;
}

static int fault(void) {
    const char *modes[] = {"fault-warm", "fault-run"}, *expected[] = {"warm\n", "faulted\n"};
    for (int i = 0; i < 2; ++i) {
        FILE *out;
        char line[256];
        pid_t pid = start(modes[i], NULL, &out, NULL);
        if (pid < 0 || finish(pid, out, line, sizeof(line)) || strcmp(line, expected[i])) {
            printf("FAILED: %s: %s", modes[i], line);
            return 1;
        }
    }
    printf("PASSED\n");
    return 0;
}

// ---- linked ----

static volatile int linked_stop;
static volatile long linked_loops;

__attribute__((noinline)) static void linked_loop(void) {
    while (!linked_stop) ++linked_loops;
}

__attribute__((noinline)) static void *linked_thread(void *unused) {
    (void)unused;
    linked_loop();
    return NULL;
}

// The thread loops; with `leave`, the program's page that the loop is on is made writable and not
// again meanwhile, which makes the process leave sharing.
static int linked_process(int leave) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, linked_thread, NULL)) return fail("pthread_create");
    while (linked_loops < 1000000) usleep(1000);
    if (leave) {
        uintptr_t page = (uintptr_t)linked_loop & ~(uintptr_t)4095;
        if (mprotect((void *)page, 4096, PROT_READ | PROT_WRITE | PROT_EXEC) ||
            mprotect((void *)page, 4096, PROT_READ | PROT_EXEC))
            return fail("mprotect");
    }
    linked_stop = 1;
    pthread_join(thread, NULL);
    printf(leave ? "left\n" : "warm\n");
    return 0;
}

static int linked(void) {
    const char *modes[] = {"linked-warm", "linked-run"}, *expected[] = {"warm\n", "left\n"};
    for (int i = 0; i < 2; ++i) {
        FILE *out;
        char line[256];
        pid_t pid = start(modes[i], NULL, &out, NULL);
        if (pid < 0 || finish(pid, out, line, sizeof(line)) || strcmp(line, expected[i])) {
            printf("FAILED: %s: %s", modes[i], line);
            return 1;
        }
    }
    printf("PASSED\n");
    return 0;
}

int main(int argc, char **argv) {
    const char *named = getenv("SHARE_SELF");
    ssize_t length = named ? (ssize_t)snprintf(self, sizeof(self), "%s", named)
                           : readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (length <= 0 || (size_t)length >= sizeof(self)) return fail("readlink");
    self[length] = 0;
    snprintf(directory, sizeof(directory), "%s", self);
    char *slash = strrchr(directory, '/');
    if (slash) *slash = 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *mode = argc > 1 ? argv[1] : "";
    const char *argument = argc > 2 ? argv[2] : "";
    if (!strcmp(mode, "adopt")) return adopt();
    if (!strcmp(mode, "work")) return work();
    if (!strcmp(mode, "hazard")) return hazard(!strcmp(argument, "strict"));
    if (!strcmp(mode, "order")) return order(argument);
    if (!strcmp(mode, "patch") || !strcmp(mode, "reload") || !strcmp(mode, "fixed")) return patch(mode, !strcmp(argument, "strict"));
    if (!strcmp(mode, "rejoin")) return rejoin(argument);
    if (!strcmp(mode, "forkspace")) return forkspace();
    if (!strcmp(mode, "patcher")) return patcher(argument);
    if (!strcmp(mode, "sibling")) return sibling();
    if (!strcmp(mode, "fault")) return fault();
    if (!strcmp(mode, "fault-warm")) return fault_warm();
    if (!strcmp(mode, "fault-run")) return fault_run();
    if (!strcmp(mode, "linked")) return linked();
    if (!strcmp(mode, "linked-warm")) return linked_process(0);
    if (!strcmp(mode, "linked-run")) return linked_process(1);
    fprintf(stderr, "usage: share adopt|hazard|patch|reload|fixed|rejoin|forkspace|fault|linked\n");
    return 2;
}
#endif
