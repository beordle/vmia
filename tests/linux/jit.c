// Guest program for the engines under stress: code that changes as it runs, as JIT compilers make
// it, and threads interrupted all the time (tests/linux/run.sh, runtime/tools/wine_smoke.sh). Each
// mode prints "ok MODE ..." or "FAIL MODE: ..." and exits with 0 when it passed.
//
//   jit churn [N]   writes a function into a read-write-execute page and runs it, N times (default
//                   20000), each time with other code: every version is a translation of its own,
//                   which an engine that never reuses its code space runs out of. Meanwhile one
//                   thread spins in a loop that makes no system call, another runs generated
//                   code of its own, and a third makes system calls between calls of its own
//                   generated code, so that space is only reused once none runs in it.
//   jit kicks [N]   sends a thread N signals (default 20000), each soon after the one before, while
//                   it runs indirect jumps, calls and returns with known values in the registers
//                   they leave alone, and stores through fs: into a page of code it runs, which
//                   the engine watches for writes: the engine interrupts it anywhere in those
//                   translations, also where they keep guest registers on the guest's stack.
//   jit smc [N]     one thread rewrites a function N times (default 20000) while three others call
//                   it: a caller that saw a version published must run that version or a later
//                   one, never an older one, and a write must never fault.
//   jit relink [N]  three threads run a loop of read-execute code made of many blocks, each ending
//                   in a direct jump, while the main thread changes the code's protection N times
//                   (default 20000), each change undoing the engine's links of those jumps, which
//                   the threads then link again: the engine rewrites jumps other threads are
//                   running all the time, and each must go where it went before or where it goes
//                   now, never anywhere else.
//   jit neighbour [N] one thread rewrites a function at the end of a read-write-execute page N
//                   times (default 20000) while another calls it, and two more write data into
//                   the next page meanwhile: the engine watches that page too while it
//                   translates the function (a block may run into it), and a write that faulted
//                   meanwhile must be retried, never reach the guest as SIGSEGV.
//   jit forms [N]   smc with every store form the engine can replay (engine/shadow/watch.h): byte,
//                   word, dword and qword moves from registers and immediates, MOVNTI, and 8 and
//                   16 bytes from XMM registers, N rewrites (default 20000), while three threads
//                   call the function, a fourth calls a function in each other 4 KiB of the same
//                   16 KiB, and two more count, each in a word of its own, in the page the function
//                   is in: a write the engine does for the guest must never be lost, nor run as it
//                   was before.
//   jit burst [N]   writes N functions (default 2000) of 4 KiB each, a byte at a time, into a page
//                   the program runs code from, and runs each: a page written that fast is made
//                   writable for a while, and code written then must still never run stale.
//   jit dual [N]    two anonymous files, each mapped writable at one address and executable at
//                   another: rewrites a function in one through its writable view N times (default
//                   20000) while threads call it and a function of the other file, and the main
//                   thread changes the protection of memory of neither now and then.
//   jit dual-page [N] an anonymous file mapped writable at one address and executable at another,
//                   with many functions on one page: each round (N, default 2000) runs them all,
//                   rewrites one through the writable view and runs them all again, and now and
//                   then writes one through a second writable view mapped for the purpose, or
//                   makes the first one read-only and writable again: the engine watches the
//                   writable views of a page once for all its blocks (engine/shadow/watch.c,
//                   ShadowSharedPage.armed), and every view that is writable at any time must
//                   still make the code it changes run as it is now.
//   jit grow [N]    writes N functions (default 200000) into memory it then makes read-execute, and
//                   runs them one after another, each a block the engine translates, while three
//                   threads call ones already run, at random and the newest, through one call
//                   site: more blocks than the lookup table holds, so calls it misses look in the
//                   engine's block buckets without its lock while they double (engine/shadow/
//                   x86_64.c, grow_buckets_locked), and each call must return its own function's
//                   value.
//   jit remap [N]   rewrites functions in read-write-execute pages and calls them, N times (default
//                   100000), a few times in each page, in batches: the main thread calls a batch of
//                   functions, then writes them while two threads change the protection of pages
//                   of another mapping, a bounded number of times for each batch, each change
//                   splitting or merging the guest's memory regions: the engine drops a function's
//                   translation at each write, in the write's fault, and must not read the memory
//                   map meanwhile without the lock the changes hold (it read the tree of regions
//                   while another thread rebuilt it, and the host process died of SIGSEGV: npm
//                   under vmia).
//   jit hot [N]     a loop in a read-write-execute page that calls one function there and ends in
//                   another, run until any engine has compiled it, then changed in one place and run
//                   again, N times (default 200): by a store, by read(2) into the page, and by a
//                   forked child, whose parent must not see it. In each round another loop there also
//                   changes the function it calls next, at every turn.
//
// The threads beside the main thread in smc, neighbour, forms, dual and remap follow its rounds: a
// bounded amount of work for each, then a wait on a futex for the next (await_turn), never a spin,
// a sched_yield or a time limit, so that a run does the same work on a busy machine as on an idle
// one.

#define _GNU_SOURCE
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { PAGE = 4096 };

typedef int (*Generated)(void);

static int failed(const char *mode, const char *what, long detail) {
    printf("FAIL %s: %s (%ld)\n", mode, what, detail);
    return 1;
}

static void emit_return(unsigned char *code, int value) { // mov eax, value; ret
    code[0] = 0xb8;
    memcpy(code + 1, &value, sizeof(value));
    code[5] = 0xc3;
}

static unsigned char *map_code(size_t size) {
    void *code = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return code == MAP_FAILED ? NULL : code;
}

// Every call to generated code goes through one call site, as call_site in smoke.c.
__attribute__((noinline)) static int call_site(Generated run) { return run(); }

static atomic_int stop;
static atomic_long spins;

static void futex_wait(atomic_int *word, int value) {
    syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, value, NULL, NULL, 0);
}
static void futex_wake(atomic_int *word) { syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0); }

// Threads that follow the main thread's steps rather than run free: each does a bounded amount of
// work for each step it sees, then sleeps until the next one, so that the work of a run is the
// same on a busy machine as on an idle one and none of its threads takes the CPU from the others
// while it waits (spinning threads, or ones yielding with sched_yield, made a run on a loaded
// machine many times as long as on an idle one, natively too). The main thread waits for them on a
// futex as well. No wait has a time limit.
static atomic_int turn; // the main thread's steps, and one more when it stops
static atomic_int progress, progress_waiting; // the followers' reports; whether the main thread waits for one

static void next_turn(void) {
    atomic_fetch_add(&turn, 1);
    futex_wake(&turn);
}
// Waits for a step after `seen`, and returns it.
static int await_turn(int seen) {
    int now;
    while ((now = atomic_load(&turn)) == seen) futex_wait(&turn, seen);
    return now;
}
// A follower did something the main thread may wait for (after it stored what that was).
static void report_progress(void) {
    atomic_fetch_add(&progress, 1);
    if (atomic_load(&progress_waiting)) futex_wake(&progress);
}
// Waits until `*value` is at least `least`, as reported by report_progress.
static void await_at_least(atomic_long *value, long least) {
    for (int seen; seen = atomic_load(&progress), atomic_load(value) < least;) {
        atomic_store(&progress_waiting, 1);
        if (atomic_load(&progress) == seen && atomic_load(value) < least) futex_wait(&progress, seen);
        atomic_store(&progress_waiting, 0);
    }
}

// A loop without system calls: an engine that wants the thread out of its code must interrupt it.
static void *spin(void *unused) {
    (void)unused;
    unsigned long x = 1;
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        for (int i = 0; i < 1000; ++i) x = x * 6364136223846793005ul + 1442695040888963407ul;
        atomic_fetch_add_explicit(&spins, 1, memory_order_relaxed);
    }
    return (void *)(uintptr_t)(x & 1);
}

// Generated code that does not change, which runs all the time.
static atomic_long steady_wrong;
static void *steady(void *code) {
    emit_return(code, 1234);
    while (!atomic_load_explicit(&stop, memory_order_relaxed))
        if (call_site((Generated)code) != 1234) atomic_fetch_add(&steady_wrong, 1);
    return NULL;
}

// System calls one after another, each going back into generated code: the engine finds where to
// go on without its locks (engine/shadow/x86_64.c, continue_unlocked), while code space is reused.
static atomic_long calls;
static void *calling(void *code) {
    emit_return(code, 4321);
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        if (getpid() <= 0 || call_site((Generated)code) != 4321) atomic_fetch_add(&steady_wrong, 1);
        atomic_fetch_add_explicit(&calls, 1, memory_order_relaxed);
    }
    return NULL;
}

static int run_churn(long rounds) {
    unsigned char *code = map_code(PAGE), *other = map_code(PAGE), *third = map_code(PAGE);
    if (!code || !other || !third) return failed("churn", "mmap", 0);
    pthread_t spinner, runner, caller;
    if (pthread_create(&spinner, NULL, spin, NULL) || pthread_create(&runner, NULL, steady, other) ||
        pthread_create(&caller, NULL, calling, third))
        return failed("churn", "pthread_create", 0);
    long wrong = 0;
    for (long i = 0; i < rounds; ++i) {
        // Each version at another place in the page: a block of its own, at its own RIP.
        unsigned char *at = code + (i % 64) * 64;
        emit_return(at, (int)i);
        int got = call_site((Generated)at);
        if (got != (int)i && !wrong++) printf("churn: round %ld ran %d\n", i, got);
    }
    atomic_store(&stop, 1);
    pthread_join(spinner, NULL);
    pthread_join(runner, NULL);
    pthread_join(caller, NULL);
    if (wrong) return failed("churn", "stale code ran", wrong);
    if (!atomic_load(&calls)) return failed("churn", "the calling thread made no system call", 0);
    if (atomic_load(&steady_wrong)) return failed("churn", "the steady thread ran wrong code", atomic_load(&steady_wrong));
    printf("ok churn %ld\n", rounds);
    return 0;
}

// ---- kicks ------------------------------------------------------------------------------------

// branch_round(seed): an indirect jump, an indirect call and the return from it, with rax, rcx and
// rdx (which the engine's lookup borrows) holding values made from seed across each; 0 when they
// still did after, 1 when not.
int branch_round(uint64_t seed);
// fs_store_round(offset, value): stores value at fs:[offset] with r11 (which the engine borrows to
// address it) holding value too; 0 when r11 still did after, 1 when not.
int fs_store_round(int64_t offset, uint64_t value);
__asm__(".text\n"
        ".intel_syntax noprefix\n"
        ".globl branch_round\n"
        ".type branch_round, @function\n"
        "branch_round:\n"
        "    mov rax, rdi\n"
        "    mov rcx, rdi\n"
        "    not rcx\n"
        "    mov rdx, rdi\n"
        "    ror rdx, 17\n"
        "    lea r8, [rip + 1f]\n"
        "    jmp r8\n"
        "1:  call branch_check\n"
        "    jne 9f\n"
        "    lea r9, [rip + branch_leaf]\n"
        "    call r9\n"
        "    call branch_check\n"
        "    jne 9f\n"
        "    xor eax, eax\n"
        "    ret\n"
        "9:  mov eax, 1\n"
        "    ret\n"
        // ZF set when rax, rcx and rdx still hold what branch_round put there (r10 is its own).
        "branch_check:\n"
        "    cmp rax, rdi\n"
        "    jne 2f\n"
        "    mov r10, rdi\n"
        "    not r10\n"
        "    cmp rcx, r10\n"
        "    jne 2f\n"
        "    mov r10, rdi\n"
        "    ror r10, 17\n"
        "    cmp rdx, r10\n"
        "2:  ret\n"
        "branch_leaf:\n"
        "    ret\n"
        ".size branch_round, . - branch_round\n"
        ".globl fs_store_round\n"
        ".type fs_store_round, @function\n"
        "fs_store_round:\n"
        "    mov r11, rsi\n"
        "    mov qword ptr fs:[rdi], rsi\n"
        "    xor eax, eax\n"
        "    cmp r11, rsi\n"
        "    setne al\n"
        "    ret\n"
        ".size fs_store_round, . - fs_store_round\n"
        ".att_syntax prefix\n");

static atomic_long kicks_taken;
static void on_kick(int signal) {
    (void)signal;
    atomic_fetch_add_explicit(&kicks_taken, 1, memory_order_relaxed);
}

typedef struct {
    unsigned char *code; // a function at its start, a data word at its middle
    long branch_wrong, store_wrong, rounds;
} KickTarget;

static uint64_t fs_base(void) {
    uint64_t base;
    __asm__ volatile("mov %%fs:0, %0" : "=r"(base)); // the C library's thread pointer
    return base;
}

static void *kicked(void *argument) {
    KickTarget *target = argument;
    int64_t offset = (int64_t)((uint64_t)(uintptr_t)(target->code + PAGE / 2) - fs_base());
    uint64_t seed = 0x9e3779b97f4a7c15u;
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        for (int i = 0; i < 64; ++i) {
            seed = seed * 6364136223846793005u + 1442695040888963407u;
            target->branch_wrong += branch_round(seed);
        }
        // The function makes its page code the engine watches; the store then faults into it.
        call_site((Generated)target->code);
        target->store_wrong += fs_store_round(offset, seed);
        ++target->rounds;
    }
    return NULL;
}

static void pause_us(long us) {
    struct timespec t = {0, us * 1000};
    nanosleep(&t, NULL);
}

static int run_kicks(long count) {
    struct sigaction action = {.sa_handler = on_kick};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGUSR1, &action, NULL)) return failed("kicks", "sigaction", 0);
    KickTarget target = {.code = map_code(PAGE)};
    if (!target.code) return failed("kicks", "mmap", 0);
    emit_return(target.code, 7);
    pthread_t thread;
    if (pthread_create(&thread, NULL, kicked, &target)) return failed("kicks", "pthread_create", 0);
    for (long i = 0; i < count; ++i) {
        if (pthread_kill(thread, SIGUSR1)) return failed("kicks", "pthread_kill", i);
        pause_us(i % 8 ? 20 : 200);
    }
    atomic_store(&stop, 1);
    pthread_join(thread, NULL);
    if (target.branch_wrong) return failed("kicks", "a branch lost a register", target.branch_wrong);
    if (target.store_wrong) return failed("kicks", "a store through fs lost its scratch register", target.store_wrong);
    if (!atomic_load(&kicks_taken)) return failed("kicks", "no signal arrived", 0);
    printf("ok kicks %ld\n", count);
    return 0;
}

// ---- smc --------------------------------------------------------------------------------------

enum { SMC_CALLERS = 3, SMC_CALLS = 16 }; // SMC_CALLS: each caller's, at most, for each version

static unsigned char *smc_code; // `mov eax, VERSION; ret`: a write changes only the imm32
static atomic_long smc_version; // the newest version written, published after it
static atomic_long smc_done[SMC_CALLERS]; // the version each caller last ran after it was published
static atomic_long smc_stale;

static void *smc_caller(void *argument) {
    long index = (long)(intptr_t)argument;
    for (int seen = 0; seen = await_turn(seen), !atomic_load(&stop);)
        for (int i = 0; i < SMC_CALLS; ++i) {
            long version = atomic_load_explicit(&smc_version, memory_order_acquire);
            int got = call_site((Generated)smc_code);
            // A later version is fine (the writer went on meanwhile); an older one is code the engine
            // translated from bytes it read before the write and kept after it.
            if (got < version && !atomic_fetch_add(&smc_stale, 1))
                printf("smc: caller %ld saw version %ld published and ran %d\n", index, version, got);
            atomic_store_explicit(&smc_done[index], version, memory_order_release);
            report_progress();
        }
    return NULL;
}

static int run_smc(long rounds) {
    if (!(smc_code = map_code(PAGE))) return failed("smc", "mmap", 0);
    emit_return(smc_code, 0);
    pthread_t callers[SMC_CALLERS];
    for (long i = 0; i < SMC_CALLERS; ++i)
        if (pthread_create(&callers[i], NULL, smc_caller, (void *)(intptr_t)i)) return failed("smc", "pthread_create", i);
    for (long v = 1; v <= rounds; ++v) {
        // Each write faults on the watched page; the callers then translate the function again,
        // while the next write may already come.
        int imm = (int)v;
        __atomic_store_n((int *)(void *)(smc_code + 1), imm, __ATOMIC_RELAXED);
        atomic_store_explicit(&smc_version, v, memory_order_release);
        next_turn();
        for (int i = 0; i < SMC_CALLERS; ++i) await_at_least(&smc_done[i], v - 1);
    }
    atomic_store(&stop, 1);
    next_turn();
    for (int i = 0; i < SMC_CALLERS; ++i) pthread_join(callers[i], NULL);
    if (atomic_load(&smc_stale)) return failed("smc", "a caller ran an older version than it saw published", atomic_load(&smc_stale));
    printf("ok smc %ld\n", rounds);
    return 0;
}

// ---- relink -----------------------------------------------------------------------------------

enum { RELINK_CALLERS = 3, RELINK_BLOCKS = 64, RELINK_PASSES = 2000 };

static unsigned char *relink_code;
static atomic_long relink_wrong, relink_calls;

// Writes `int loop(int n)`: RELINK_BLOCKS blocks of `add eax, 1`, a few NOPs and a `jmp` to the
// next, run n times over; it returns RELINK_BLOCKS * n. The NOPs differ from block to block, so
// that the translations' jumps fall everywhere in a cache line, also across two of them.
static void write_relink(unsigned char *code) {
    unsigned char *p = code;
    *p++ = 0x89; *p++ = 0xf9; // mov ecx, edi
    *p++ = 0x31; *p++ = 0xc0; // xor eax, eax
    unsigned char *first = p;
    for (int block = 0; block < RELINK_BLOCKS; ++block) {
        *p++ = 0x83; *p++ = 0xc0; *p++ = 0x01; // add eax, 1
        for (int nop = 0; nop < block * 7 % 13; ++nop) *p++ = 0x90;
        *p++ = 0xe9; memset(p, 0, 4); p += 4; // jmp to what follows: a block of its own
    }
    *p++ = 0xff; *p++ = 0xc9; // dec ecx
    int32_t back = (int32_t)(first - (p + 6));
    *p++ = 0x0f; *p++ = 0x85; memcpy(p, &back, 4); p += 4; // jnz first
    *p++ = 0xc3; // ret
}

static void *relink_caller(void *unused) {
    (void)unused;
    int (*loop)(int) = (int (*)(int))(void *)relink_code;
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        int got = loop(RELINK_PASSES);
        if (got != RELINK_BLOCKS * RELINK_PASSES && !atomic_fetch_add(&relink_wrong, 1))
            printf("relink: the loop returned %d, not %d\n", got, RELINK_BLOCKS * RELINK_PASSES);
        atomic_fetch_add_explicit(&relink_calls, 1, memory_order_relaxed);
    }
    return NULL;
}

static int run_relink(long rounds) {
    if (!(relink_code = map_code(PAGE))) return failed("relink", "mmap", 0);
    write_relink(relink_code);
    // Code that cannot change is what the engine links its jumps in.
    if (mprotect(relink_code, PAGE, PROT_READ | PROT_EXEC)) return failed("relink", "mprotect", 0);
    pthread_t callers[RELINK_CALLERS];
    for (long i = 0; i < RELINK_CALLERS; ++i)
        if (pthread_create(&callers[i], NULL, relink_caller, NULL)) return failed("relink", "pthread_create", i);
    for (long i = 0; i < rounds; ++i) {
        // The same protection again: still a change of the mapping, which drops the translations
        // of its code and undoes the links into it.
        if (mprotect(relink_code, PAGE, PROT_READ | PROT_EXEC)) return failed("relink", "mprotect", i);
        pause_us(20);
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < RELINK_CALLERS; ++i) pthread_join(callers[i], NULL);
    if (atomic_load(&relink_wrong)) return failed("relink", "a loop went wrong", atomic_load(&relink_wrong));
    if (!atomic_load(&relink_calls)) return failed("relink", "no loop finished", 0);
    printf("ok relink %ld\n", rounds);
    return 0;
}

// ---- neighbour --------------------------------------------------------------------------------

// For each version: each writer's stores and the caller's calls, at most.
enum { NEIGHBOUR_WRITERS = 2, NEIGHBOUR_STORES = 256, NEIGHBOUR_CALLS = 16 };

static unsigned char *neighbour_code; // two pages: the function 16 bytes before the second
static atomic_long neighbour_version, neighbour_done, neighbour_stale, neighbour_writes;

static void *neighbour_caller(void *unused) {
    (void)unused;
    Generated run = (Generated)(void *)(neighbour_code + PAGE - 16);
    for (int seen = 0; seen = await_turn(seen), !atomic_load(&stop);)
        for (int i = 0; i < NEIGHBOUR_CALLS; ++i) {
            long version = atomic_load_explicit(&neighbour_version, memory_order_acquire);
            if (call_site(run) < version) atomic_fetch_add(&neighbour_stale, 1);
            atomic_store_explicit(&neighbour_done, version, memory_order_release);
            report_progress();
        }
    return NULL;
}

static void *neighbour_writer(void *argument) {
    volatile long *data = (volatile long *)(void *)(neighbour_code + PAGE) + (intptr_t)argument * 64;
    long writes = 0;
    for (int seen = 0; seen = await_turn(seen), !atomic_load(&stop);)
        for (int i = 0; i < NEIGHBOUR_STORES; ++i, ++writes) data[writes % 64] = writes;
    atomic_fetch_add(&neighbour_writes, writes);
    return NULL;
}

static int run_neighbour(long rounds) {
    if (!(neighbour_code = map_code(2 * PAGE))) return failed("neighbour", "mmap", 0);
    emit_return(neighbour_code + PAGE - 16, 0);
    pthread_t caller, writers[NEIGHBOUR_WRITERS];
    if (pthread_create(&caller, NULL, neighbour_caller, NULL)) return failed("neighbour", "pthread_create", 0);
    for (long i = 0; i < NEIGHBOUR_WRITERS; ++i)
        if (pthread_create(&writers[i], NULL, neighbour_writer, (void *)(intptr_t)i))
            return failed("neighbour", "pthread_create", i + 1);
    for (long v = 1; v <= rounds; ++v) {
        // The write drops the function's translation; the caller's next call translates it again,
        // watching both pages meanwhile.
        __atomic_store_n((int *)(void *)(neighbour_code + PAGE - 15), (int)v, __ATOMIC_RELAXED);
        atomic_store_explicit(&neighbour_version, v, memory_order_release);
        next_turn();
        await_at_least(&neighbour_done, v);
    }
    atomic_store(&stop, 1);
    next_turn();
    pthread_join(caller, NULL);
    for (int i = 0; i < NEIGHBOUR_WRITERS; ++i) pthread_join(writers[i], NULL);
    if (atomic_load(&neighbour_stale)) return failed("neighbour", "the caller ran an older version", atomic_load(&neighbour_stale));
    if (!atomic_load(&neighbour_writes)) return failed("neighbour", "no data was written", 0);
    printf("ok neighbour %ld\n", rounds);
    return 0;
}

// ---- forms ------------------------------------------------------------------------------------

// For each version the main thread writes, each caller makes FORMS_CALLS calls, the neighbours
// FORMS_SWEEPS sweeps and each counter FORMS_STORES stores, at most, before they wait for the next
// (await_turn): they run while the main thread writes, and stop when it cannot go on.
enum { FORMS_CALLERS = 3, FORMS_COUNTERS = 2, FORMS_SPAN = 4 * PAGE, FORMS_CALLS = 16, FORMS_SWEEPS = 4, FORMS_STORES = 64 };

// 16 KiB: the function at the start, the counters at the end of its 4 KiB, a function at the start
// of each other 4 KiB (each returns its index).
static unsigned char *forms_code;
static atomic_long forms_version, forms_done[FORMS_CALLERS], forms_stale, forms_wrong;
static long forms_counted[FORMS_COUNTERS];

static void *forms_caller(void *argument) {
    long index = (long)(intptr_t)argument;
    for (int seen = 0; seen = await_turn(seen), !atomic_load(&stop);)
        for (int i = 0; i < FORMS_CALLS; ++i) {
            long version = atomic_load_explicit(&forms_version, memory_order_acquire);
            int got = call_site((Generated)forms_code);
            if (got < version && !atomic_fetch_add(&forms_stale, 1))
                printf("forms: caller %ld saw version %ld published and ran %d\n", index, version, got);
            atomic_store_explicit(&forms_done[index], version, memory_order_release);
            report_progress();
        }
    return NULL;
}

static void *forms_neighbours(void *unused) {
    (void)unused;
    for (int seen = 0; seen = await_turn(seen), !atomic_load(&stop);)
        for (int sweep = 0; sweep < FORMS_SWEEPS; ++sweep)
            for (int i = 1; i < FORMS_SPAN / PAGE; ++i)
                if (call_site((Generated)(void *)(forms_code + i * PAGE)) != i) atomic_fetch_add(&forms_wrong, 1);
    return NULL;
}

// Counts in a word of the function's page, each count a plain store of it: one store the engine
// replays with a stale value, or that it loses, and the word comes out short.
static void *forms_counter(void *argument) {
    volatile long *word = (volatile long *)(void *)(forms_code + PAGE - 64) + (intptr_t)argument * 4;
    long counted = 0;
    for (int seen = 0; seen = await_turn(seen), !atomic_load(&stop);)
        for (int i = 0; i < FORMS_STORES; ++i, ++counted) *word = counted + 1;
    forms_counted[(intptr_t)argument] = counted;
    return NULL;
}

// Writes version `v` of `mov eax, v; ret` at `code` (16 bytes, the rest NOPs) by store form `form`.
static void forms_write(unsigned char *code, int v, int form) {
    unsigned char bytes[16];
    emit_return(bytes, v);
    memset(bytes + 6, 0x90, 10);
    uint64_t low, high;
    memcpy(&low, bytes, 8);
    memcpy(&high, bytes + 8, 8);
    uint32_t imm = (uint32_t)v;
    switch (form) {
    case 0: // MOV r/m32, r32
        __asm__ volatile("movl %1, %0" : "=m"(*(uint32_t *)(void *)(code + 1)) : "r"(imm));
        break;
    // Stores of parts go from the most significant: a caller in between runs a version between
    // the old one and the new, or later, never an older one.
    case 1: // byte stores, MOV r/m8, r8
        for (int i = 3; i >= 0; --i)
            __asm__ volatile("movb %1, %0" : "=m"(code[1 + i]) : "q"((unsigned char)(imm >> 8 * i)));
        break;
    case 2: // MOV r/m16, r16, twice
        __asm__ volatile("movw %1, %0" : "=m"(*(uint16_t *)(void *)(code + 3)) : "r"((uint16_t)(imm >> 16)));
        __asm__ volatile("movw %1, %0" : "=m"(*(uint16_t *)(void *)(code + 1)) : "r"((uint16_t)imm));
        break;
    case 3: // MOV r/m64, r64: the whole instruction and two NOPs
        __asm__ volatile("movq %1, %0" : "=m"(*(uint64_t *)(void *)code) : "r"(low));
        break;
    case 4: // MOVNTI
        __asm__ volatile("movnti %1, %0; sfence" : "=m"(*(uint32_t *)(void *)(code + 1)) : "r"(imm));
        break;
    case 5: // MOVQ from XMM
        __asm__ volatile("movq %1, %%xmm1; movq %%xmm1, %0" : "=m"(*(uint64_t *)(void *)code) : "r"(low) : "xmm1");
        break;
    case 6: // MOVDQU from XMM: all 16 bytes
        __asm__ volatile("movq %1, %%xmm1; movq %2, %%xmm2; punpcklqdq %%xmm2, %%xmm1; movdqu %%xmm1, %0"
                         : "=m"(*(unsigned char(*)[16])(void *)code)
                         : "r"(low), "r"(high)
                         : "xmm1", "xmm2");
        break;
    default: // MOV r/m8, imm8 and MOV r/m32, imm32 (the top byte, which stays 0, and the RET), then r32
        __asm__ volatile("movb $0, %0" : "=m"(code[4]));
        __asm__ volatile("movl $0x909090c3, %0" : "=m"(*(uint32_t *)(void *)(code + 5)));
        __asm__ volatile("movl %1, %0" : "=m"(*(uint32_t *)(void *)(code + 1)) : "r"(imm));
        break;
    }
}

static int run_forms(long rounds) {
    if (!(forms_code = map_code(FORMS_SPAN))) return failed("forms", "mmap", 0);
    emit_return(forms_code, 0);
    for (int i = 1; i < FORMS_SPAN / PAGE; ++i) emit_return(forms_code + i * PAGE, i);
    pthread_t callers[FORMS_CALLERS], neighbours, counters[FORMS_COUNTERS];
    for (long i = 0; i < FORMS_CALLERS; ++i)
        if (pthread_create(&callers[i], NULL, forms_caller, (void *)(intptr_t)i)) return failed("forms", "pthread_create", i);
    if (pthread_create(&neighbours, NULL, forms_neighbours, NULL)) return failed("forms", "pthread_create", 0);
    for (long i = 0; i < FORMS_COUNTERS; ++i)
        if (pthread_create(&counters[i], NULL, forms_counter, (void *)(intptr_t)i)) return failed("forms", "pthread_create", i);
    for (long v = 1; v <= rounds; ++v) {
        forms_write(forms_code, (int)v, (int)(v % 8));
        atomic_store_explicit(&forms_version, v, memory_order_release);
        next_turn();
        for (int i = 0; i < FORMS_CALLERS; ++i) await_at_least(&forms_done[i], v - 1);
    }
    atomic_store(&stop, 1);
    next_turn();
    for (int i = 0; i < FORMS_CALLERS; ++i) pthread_join(callers[i], NULL);
    pthread_join(neighbours, NULL);
    for (int i = 0; i < FORMS_COUNTERS; ++i) {
        pthread_join(counters[i], NULL);
        long word = *((volatile long *)(void *)(forms_code + PAGE - 64) + i * 4);
        if (word != forms_counted[i]) {
            printf("forms: counter %d counted %ld, its word says %ld\n", i, forms_counted[i], word);
            return failed("forms", "a write was lost", i);
        }
    }
    if (atomic_load(&forms_stale)) return failed("forms", "a caller ran an older version than it saw published", atomic_load(&forms_stale));
    if (atomic_load(&forms_wrong)) return failed("forms", "a function in another 4 KiB went wrong", atomic_load(&forms_wrong));
    printf("ok forms %ld\n", rounds);
    return 0;
}

// ---- burst ------------------------------------------------------------------------------------

// Writes a function of `size` bytes at `code`, a byte at a time: `add eax, step` until it returns
// `value`, from `xor eax, eax`. Returns what it returns.
static int burst_write(volatile unsigned char *code, size_t size, int step) {
    size_t at = 0;
    int value = 0;
    code[at++] = 0x31, code[at++] = 0xc0; // xor eax, eax
    while (at + 3 + 1 <= size) {
        code[at++] = 0x83, code[at++] = 0xc0, code[at++] = (unsigned char)step; // add eax, step
        value += step;
    }
    while (at < size - 1) code[at++] = 0x90;
    code[at] = 0xc3;
    return value;
}

static int run_burst(long rounds) {
    unsigned char *code = map_code(2 * PAGE);
    if (!code) return failed("burst", "mmap", 0);
    // The page is code already (and watched) before the first burst.
    emit_return(code, 7);
    if (call_site((Generated)code) != 7) return failed("burst", "first call", 0);
    for (long i = 0; i < rounds; ++i) {
        unsigned char *at = code + (i & 1) * PAGE;
        int step = (int)(i % 100) + 1;
        int expected = burst_write(at, PAGE, step);
        int got = call_site((Generated)at);
        if (got != expected) {
            printf("burst: function %ld returned %d, not %d\n", i, got, expected);
            return failed("burst", "stale code ran", i);
        }
    }
    printf("ok burst %ld\n", rounds);
    return 0;
}

// ---- dual -------------------------------------------------------------------------------------

enum { DUAL_CALLERS = 2, DUAL_CALLS = 16 }; // DUAL_CALLS: each caller's, at most, for each version

static unsigned char *dual_write_a, *dual_run_a, *dual_run_b;
static atomic_long dual_version, dual_done[DUAL_CALLERS], dual_stale, dual_wrong;

static void *dual_caller(void *argument) {
    long index = (long)(intptr_t)argument;
    for (int seen = 0; seen = await_turn(seen), !atomic_load(&stop);)
        for (int i = 0; i < DUAL_CALLS; ++i) {
            long version = atomic_load_explicit(&dual_version, memory_order_acquire);
            if (call_site((Generated)dual_run_a) < version) atomic_fetch_add(&dual_stale, 1);
            if (call_site((Generated)dual_run_b) != 99) atomic_fetch_add(&dual_wrong, 1);
            atomic_store_explicit(&dual_done[index], version, memory_order_release);
            report_progress();
        }
    return NULL;
}

// An anonymous file of `size` bytes mapped writable at *writable and executable at *executable.
static int dual_map(size_t size, unsigned char **writable, unsigned char **executable) {
    int fd = (int)syscall(SYS_memfd_create, "jit-dual", 0);
    if (fd < 0 || ftruncate(fd, (off_t)size)) return -1;
    void *w = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    void *x = mmap(NULL, size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    close(fd);
    if (w == MAP_FAILED || x == MAP_FAILED) return -1;
    *writable = w;
    *executable = x;
    return 0;
}

static int run_dual(long rounds) {
    unsigned char *write_b, *other = map_code(PAGE);
    if (dual_map(PAGE, &dual_write_a, &dual_run_a) || dual_map(PAGE, &write_b, &dual_run_b) || !other)
        return failed("dual", "mmap", 0);
    emit_return(dual_write_a, 0);
    emit_return(write_b, 99);
    pthread_t callers[DUAL_CALLERS];
    for (long i = 0; i < DUAL_CALLERS; ++i)
        if (pthread_create(&callers[i], NULL, dual_caller, (void *)(intptr_t)i)) return failed("dual", "pthread_create", i);
    for (long v = 1; v <= rounds; ++v) {
        __atomic_store_n((int *)(void *)(dual_write_a + 1), (int)v, __ATOMIC_RELAXED);
        atomic_store_explicit(&dual_version, v, memory_order_release);
        if (v % 64 == 0 && mprotect(other, PAGE, v % 128 ? PROT_READ : PROT_READ | PROT_WRITE | PROT_EXEC))
            return failed("dual", "mprotect", v);
        next_turn();
        for (int i = 0; i < DUAL_CALLERS; ++i) await_at_least(&dual_done[i], v - 1);
    }
    atomic_store(&stop, 1);
    next_turn();
    for (int i = 0; i < DUAL_CALLERS; ++i) pthread_join(callers[i], NULL);
    if (atomic_load(&dual_stale)) return failed("dual", "a caller ran an older version", atomic_load(&dual_stale));
    if (atomic_load(&dual_wrong)) return failed("dual", "the other file's function went wrong", atomic_load(&dual_wrong));
    printf("ok dual %ld\n", rounds);
    return 0;
}

// dual-page: function i of the page at offset DUAL_PAGE_STRIDE * i.
enum { DUAL_PAGE_FUNCTIONS = 64, DUAL_PAGE_STRIDE = 64 };

static int dual_page_check(const unsigned char *run, const int *expected, long round) {
    for (int i = 0; i < DUAL_PAGE_FUNCTIONS; ++i) {
        int got = ((Generated)(void *)(run + DUAL_PAGE_STRIDE * i))();
        if (got != expected[i]) {
            printf("FAIL dual-page: round %ld, function %d returned %d, not %d\n", round, i, got, expected[i]);
            return 1;
        }
    }
    return 0;
}

static int run_dual_page(long rounds) {
    int fd = (int)syscall(SYS_memfd_create, "jit-dual-page", 0);
    if (fd < 0 || ftruncate(fd, PAGE)) return failed("dual-page", "memfd", 0);
    unsigned char *write = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    unsigned char *run = mmap(NULL, PAGE, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    if (write == MAP_FAILED || run == MAP_FAILED) return failed("dual-page", "mmap", 0);
    int expected[DUAL_PAGE_FUNCTIONS];
    for (int i = 0; i < DUAL_PAGE_FUNCTIONS; ++i) emit_return(write + DUAL_PAGE_STRIDE * i, expected[i] = i);
    for (long r = 1; r <= rounds; ++r) {
        if (dual_page_check(run, expected, r)) return 1;
        int k = (int)(r % DUAL_PAGE_FUNCTIONS);
        if (r % 16 == 0) {
            // A second writable view, mapped after the page's code was translated.
            unsigned char *other = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (other == MAP_FAILED) return failed("dual-page", "mmap another view", r);
            if (dual_page_check(run, expected, r)) return 1;
            emit_return(other + DUAL_PAGE_STRIDE * k, expected[k] = (int)(r * 100 + k));
            if (munmap(other, PAGE)) return failed("dual-page", "munmap", r);
        } else if (r % 16 == 8) {
            // The view read-only and writable again: a change of a mapping of the object.
            if (mprotect(write, PAGE, PROT_READ) || dual_page_check(run, expected, r) ||
                mprotect(write, PAGE, PROT_READ | PROT_WRITE))
                return failed("dual-page", "mprotect", r);
            emit_return(write + DUAL_PAGE_STRIDE * k, expected[k] = (int)(r * 100 + k));
        } else {
            emit_return(write + DUAL_PAGE_STRIDE * k, expected[k] = (int)(r * 100 + k));
        }
        if (dual_page_check(run, expected, r)) return 1;
    }
    printf("ok dual-page %ld\n", rounds);
    return 0;
}

// grow: the value function i returns, and how far the main thread has run them.
static int grow_value(long i) { return (int)(i * 7 + 3); }
static unsigned char *grow_code;
static atomic_long grow_ran, grow_wrong, grow_calls_meanwhile;
enum { GROW_CALLERS = 3, GROW_STRIDE = 16 };

static void *grow_caller(void *argument) {
    uint64_t x = 0x9e3779b97f4a7c15u * (uint64_t)((intptr_t)argument + 1);
    while (!atomic_load_explicit(&stop, memory_order_relaxed)) {
        long ran = atomic_load_explicit(&grow_ran, memory_order_acquire);
        if (!ran) continue;
        x = x * 6364136223846793005u + 1442695040888963407u;
        long i = (x >> 33) % 2 ? ran - 1 : (long)((x >> 1) % (uint64_t)ran);
        if (call_site((Generated)(grow_code + i * GROW_STRIDE)) != grow_value(i)) atomic_fetch_add(&grow_wrong, 1);
        if (atomic_load_explicit(&grow_ran, memory_order_relaxed) == ran)
            atomic_fetch_add_explicit(&grow_calls_meanwhile, 1, memory_order_relaxed);
    }
    return NULL;
}

static int run_grow(long count) {
    size_t size = ((size_t)count * GROW_STRIDE + PAGE - 1) / PAGE * PAGE;
    grow_code = map_code(size);
    if (!grow_code) return failed("grow", "mmap", 0);
    for (long i = 0; i < count; ++i) emit_return(grow_code + i * GROW_STRIDE, grow_value(i));
    if (mprotect(grow_code, size, PROT_READ | PROT_EXEC)) return failed("grow", "mprotect", 0);
    pthread_t callers[GROW_CALLERS];
    for (int i = 0; i < GROW_CALLERS; ++i)
        if (pthread_create(&callers[i], NULL, grow_caller, (void *)(intptr_t)i)) return failed("grow", "pthread_create", i);
    long wrong = 0;
    for (long i = 0; i < count; ++i) {
        if (call_site((Generated)(grow_code + i * GROW_STRIDE)) != grow_value(i) && !wrong++)
            printf("grow: function %ld returned something else\n", i);
        atomic_store_explicit(&grow_ran, i + 1, memory_order_release);
    }
    atomic_store(&stop, 1);
    for (int i = 0; i < GROW_CALLERS; ++i) pthread_join(callers[i], NULL);
    if (wrong) return failed("grow", "the main thread ran wrong code", wrong);
    if (atomic_load(&grow_wrong)) return failed("grow", "a caller ran wrong code", atomic_load(&grow_wrong));
    if (!atomic_load(&grow_calls_meanwhile)) return failed("grow", "no caller called while functions were added", 0);
    printf("ok grow %ld\n", count);
    return 0;
}

// ---- remap ------------------------------------------------------------------------------------

enum {
    REMAP_CHANGERS = 2,
    REMAP_PAGES = 64, // of the mapping the changers split and merge
    REMAP_WRITES_PER_PAGE = 4,
    REMAP_BATCH = 256, // functions called, then written, at a time
    REMAP_CHANGES_PER_BATCH = 32, // each changer's, while the main thread writes a batch
};

static unsigned char *remap_pages;
static atomic_long remap_changes, remap_failed;
static atomic_long remap_started; // changers that began a batch's changes, which the main thread waits for

// Each changer flips the protection of its pages, one after another: every second page read-only
// splits the mapping into REMAP_PAGES regions, and read-write again merges them. It makes
// REMAP_CHANGES_PER_BATCH changes for each batch the main thread begins, and waits for the next:
// the work of a run is the same on a busy machine as on an idle one, and the threads hand over to
// each other once a batch, not once a call (every hand-over waits for the host's scheduler).
static void *remap_changer(void *argument) {
    long first = (long)(intptr_t)argument, changes = 0;
    const long slots = REMAP_PAGES / (2 * REMAP_CHANGERS);
    for (int seen = 0; seen = await_turn(seen), !atomic_load(&stop);) {
        atomic_fetch_add(&remap_started, 1);
        report_progress();
        for (int i = 0; i < REMAP_CHANGES_PER_BATCH; ++i, ++changes) {
            long page = 2 * first + changes % slots * 2 * REMAP_CHANGERS;
            int protection = (changes / slots & 1) ? PROT_READ | PROT_WRITE : PROT_READ;
            if (mprotect(remap_pages + page * PAGE, PAGE, protection)) atomic_fetch_add(&remap_failed, 1);
        }
    }
    atomic_fetch_add(&remap_changes, changes);
    return NULL;
}

static int run_remap(long rounds) {
    // A function in each of many pages, each rewritten a few times only: an engine that stops
    // watching a page written often (and checks its code instead) still takes the first writes of
    // every page as faults.
    long count = rounds / REMAP_WRITES_PER_PAGE + 1;
    unsigned char *code = map_code((size_t)count * PAGE);
    int *latest = calloc((size_t)count, sizeof *latest); // the version each function was last given
    if (!code || !latest) return failed("remap", "mmap", 0);
    void *pages = mmap(NULL, REMAP_PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED) return failed("remap", "mmap", 1);
    remap_pages = pages;
    for (long i = 0; i < count; ++i) emit_return(code + i * PAGE, 0);
    pthread_t changers[REMAP_CHANGERS];
    for (long i = 0; i < REMAP_CHANGERS; ++i)
        if (pthread_create(&changers[i], NULL, remap_changer, (void *)(intptr_t)i)) return failed("remap", "pthread_create", i);
    long wrong = 0;
    for (long first = 1, batch = 1; first <= rounds; first += REMAP_BATCH, ++batch) {
        long last = first + REMAP_BATCH - 1 < rounds ? first + REMAP_BATCH - 1 : rounds;
        // Each function of the batch runs its last version, and the engine translates it and
        // watches its page.
        for (long v = first; v <= last; ++v) {
            long at = v % count;
            int got = call_site((Generated)(void *)(code + at * PAGE));
            if (got != latest[at] && !wrong++) printf("remap: function %ld ran version %d, not %d\n", at, got, latest[at]);
        }
        // The changers begin; then each write faults on a watched page, and drops its function's
        // translation in the fault, while they change the memory map.
        next_turn();
        await_at_least(&remap_started, REMAP_CHANGERS * batch);
        for (long v = first; v <= last; ++v) {
            long at = v % count;
            __atomic_store_n((int *)(void *)(code + at * PAGE + 1), (int)v, __ATOMIC_RELAXED);
            latest[at] = (int)v;
        }
    }
    atomic_store(&stop, 1);
    next_turn();
    for (int i = 0; i < REMAP_CHANGERS; ++i) pthread_join(changers[i], NULL);
    for (long at = 0; at < count; ++at) {
        int got = call_site((Generated)(void *)(code + at * PAGE));
        if (got != latest[at] && !wrong++) printf("remap: function %ld ran version %d, not %d\n", at, got, latest[at]);
    }
    if (wrong) return failed("remap", "a function ran an older version", wrong);
    if (atomic_load(&remap_failed)) return failed("remap", "mprotect", atomic_load(&remap_failed));
    if (!atomic_load(&remap_changes)) return failed("remap", "no protection changed", 0);
    printf("ok remap %ld\n", rounds);
    return 0;
}

// ---- hot --------------------------------------------------------------------------------------

typedef unsigned (*Loop)(unsigned turns);
enum { HOT_ADD = 0x03, HOT_CALLED = 0x41, HOT_END = 0x81, HOT_CHANGES = 0xc0, HOT_TURNS = 20000, HOT_OWN_TURNS = 3000 };
static const struct {
    unsigned char at, size, bytes[24];
} hot_code[] = {
    // 0x00: xor eax, eax; 0x02: add eax, A; call 0x40; dec edi; jnz 0x02; jmp 0x80
    {0x00, 21, {0x31, 0xc0, 0x05, 0, 0, 0, 0, 0xe8, 0x34, 0, 0, 0, 0xff, 0xcf, 0x75, 0xf2, 0xe9, 0x6b, 0, 0, 0}},
    {0x40, 6, {0x05, 0, 0, 0, 0, 0xc3}}, // add eax, B; ret
    {0x80, 6, {0x05, 0, 0, 0, 0, 0xc3}}, // add eax, C; ret
    // 0xc0: xor eax, eax; 0xc2: inc dword [B]; call 0x40; dec edi; jnz 0xc2; ret
    {HOT_CHANGES, 18, {0x31, 0xc0, 0xff, 0x05, 0x79, 0xff, 0xff, 0xff, 0xe8, 0x73, 0xff, 0xff, 0xff, 0xff, 0xcf, 0x75, 0xf1, 0xc3}},
};
static unsigned char *hot_page;

static unsigned hot_operand(int at) {
    unsigned v;
    memcpy(&v, hot_page + at, sizeof v);
    return v;
}

static int hot_wrong(long round, const char *after) {
    unsigned a = hot_operand(HOT_ADD), b = hot_operand(HOT_CALLED), c = hot_operand(HOT_END);
    unsigned got = ((Loop)(void *)hot_page)(HOT_TURNS), want = HOT_TURNS * (a + b) + c;
    if (got != want) printf("hot: round %ld, after %s: %u, not %u\n", round, after, got, want);
    return got != want;
}

static int run_hot(long rounds) {
    if (!(hot_page = map_code(PAGE))) return failed("hot", "mmap", 0);
    for (size_t i = 0; i < sizeof hot_code / sizeof hot_code[0]; ++i)
        memcpy(hot_page + hot_code[i].at, hot_code[i].bytes, hot_code[i].size);
    static const int operands[] = {HOT_ADD, HOT_CALLED, HOT_END};
    int ends[2], wrong = 0;
    if (pipe(ends)) return failed("hot", "pipe", 0);
    for (long round = 1; round <= rounds && !wrong; ++round) {
        unsigned char *operand = hot_page + operands[round % 3];
        unsigned value = (unsigned)round * 7919u;
        wrong += hot_wrong(round, "nothing");
        if (round % 2) {
            memcpy(operand, &value, sizeof value);
            wrong += hot_wrong(round, "a store");
        } else {
            if (write(ends[1], &value, sizeof value) != sizeof value || read(ends[0], operand, sizeof value) != sizeof value)
                return failed("hot", "read into the page", round);
            wrong += hot_wrong(round, "read(2)");
        }
        if (round % 32 == 0) {
            pid_t child = fork();
            if (child < 0) return failed("hot", "fork", round);
            if (!child) {
                memcpy(operand, &round, sizeof value);
                _exit(hot_wrong(round, "a store of the child") || hot_wrong(round, "a store of the child"));
            }
            wrong += hot_wrong(round, "a fork");
            int status = -1;
            if (waitpid(child, &status, 0) != child || status) return failed("hot", "the child", status);
            wrong += hot_wrong(round, "the child's store");
        }
        unsigned before = hot_operand(HOT_CALLED), turns = HOT_OWN_TURNS;
        unsigned got = ((Loop)(void *)(hot_page + HOT_CHANGES))(turns), want = turns * before + turns * (turns + 1) / 2;
        if (got != want && ++wrong) printf("hot: round %ld: the loop that changes itself: %u, not %u\n", round, got, want);
    }
    if (wrong) return failed("hot", "code ran as it was before", wrong);
    printf("ok hot %ld\n", rounds);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    long count = argc > 2 ? atol(argv[2]) : 20000;
    if (argc >= 2 && !strcmp(argv[1], "churn")) return run_churn(count);
    if (argc >= 2 && !strcmp(argv[1], "kicks")) return run_kicks(count);
    if (argc >= 2 && !strcmp(argv[1], "smc")) return run_smc(count);
    if (argc >= 2 && !strcmp(argv[1], "relink")) return run_relink(count);
    if (argc >= 2 && !strcmp(argv[1], "neighbour")) return run_neighbour(count);
    if (argc >= 2 && !strcmp(argv[1], "forms")) return run_forms(count);
    if (argc >= 2 && !strcmp(argv[1], "burst")) return run_burst(argc > 2 ? count : 2000);
    if (argc >= 2 && !strcmp(argv[1], "dual")) return run_dual(count);
    if (argc >= 2 && !strcmp(argv[1], "dual-page")) return run_dual_page(argc > 2 ? count : 2000);
    if (argc >= 2 && !strcmp(argv[1], "grow")) return run_grow(argc > 2 ? count : 200000);
    if (argc >= 2 && !strcmp(argv[1], "remap")) return run_remap(argc > 2 ? count : 100000);
    if (argc >= 2 && !strcmp(argv[1], "hot")) return run_hot(argc > 2 ? count : 200);
    fprintf(stderr, "usage: jit churn|kicks|smc|relink|neighbour|forms|burst|dual|dual-page|grow|remap|hot [N]\n");
    return 2;
}
