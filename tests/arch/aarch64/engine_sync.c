// The AArch64 engine itself (engine/shadow/aarch64.c with engine/shadow/watch.c), end to end on an
// aarch64 CPU (run.sh runs it under qemu-aarch64): guest code that patches other guest code, with
// and without saying so (IC IVAU, completed by a DSB), on a host this file provides: guest memory
// at the same addresses on the host, a second, always writable view of it for replayed stores, and
// the write fault handler a worker has. Checked, each patched function's value as the guest calls
// it after the patch:
//
// - trust: a page whose every write the guest names is trusted after SHADOW_WATCH_TRUST of them;
//   its later patches take no fault and its code goes by the guest's word alone;
// - another thread calling a function that one thread patches, on the trusted page and on a page
//   still watched: it only ever runs a value that was written, and sees the last;
// - a guest that never says (no IC IVAU): its page stays watched, every patch faults and is seen;
// - the way back: on the trusted page, code changed without a word is found at the next word for
//   the page (the audit) and the page is watched again, for good.
//
// Prints what each phase cost the host: write faults, protection changes, translations.

#include "engine/shadow/aarch64.h"
#include "engine/shadow/watch.h"
#include "check.h"

#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

enum { PAGE = FN_PAGE_SIZE, CODE_PAGES = 4, CODE_BYTES = CODE_PAGES * PAGE, ROUNDS = 64 };

// Guest code. Page 0: the patchers and the caller loop; page 1: F; page 2: H (patched without a
// word); page 3: nothing.
enum {
    PATCH_SAY = 0x000,   // str w1, [x2]; dc cvau, x2; dsb ish; ic ivau, x2; dsb ish; isb; blr x2; svc
    PATCH_SILENT = 0x040, // str w1, [x2]; blr x2; svc
    SAY_ONLY = 0x060,    // ic ivau, x3; dsb ish; isb; blr x2; svc
    CALLER = 0x080,      // calls x2 until it returns x3, every value in [x5, x3] (else brk)
    SAY_KEEPS = 0x0c0,   // cmp x1, x1; ic ivau, x2; ic ivau, x17; b.ne brk; svc
    F_OFFSET = PAGE,
    F_OTHER_LINE = PAGE + 0x800, // another 1 KiB unit of F's page
    H_OFFSET = 2 * PAGE,
};

static const uint32_t patch_say[] = {0xb9000041u, 0xd50b7b22u, 0xd5033b9fu, 0xd50b7522u,
                                     0xd5033b9fu, 0xd5033fdfu, 0xd63f0040u, 0xd4000001u};
static const uint32_t patch_silent[] = {0xb9000041u, 0xd63f0040u, 0xd4000001u};
static const uint32_t say_only[] = {0xd50b7523u, 0xd5033b9fu, 0xd5033fdfu, 0xd63f0040u, 0xd4000001u};
static const uint32_t caller[] = {
    0xd63f0040u, // blr x2
    0xeb03001fu, // cmp x0, x3
    0x540000c0u, // b.eq svc
    0xeb05001fu, // cmp x0, x5
    0x540000a3u, // b.lo brk
    0xeb03001fu, // cmp x0, x3
    0x54000068u, // b.hi brk
    0x17fffff9u, // b blr
    0xd4000001u, // svc #0
    0xd4200000u, // brk #0
};

static const uint32_t say_keeps[] = {0xeb01003fu, 0xd50b7522u, 0xd50b7531u, 0x54000041u, 0xd4000001u, 0xd4200000u};

static uint32_t movz_w0(unsigned value) { return 0x52800000u | (value & 0xffffu) << 5; }
static const uint32_t RET = 0xd65f03c0u;

static unsigned char *code;  // the guest's view (guest address == host address)
static unsigned char *alias; // always writable
static GuestRegion region;
static GuestMemory memory = {.regions = &region, .region_count = 1, .page_size = PAGE};
static const uintptr_t no_bias = 0;
static pthread_mutex_t engine_lock = PTHREAD_MUTEX_INITIALIZER;

static void *allocate_code(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void release_code(void *address, size_t size) { munmap(address, size); }
static void write_code(void *destination, const void *source, size_t size) {
    memcpy(destination, source, size);
    __builtin___clear_cache((char *)destination, (char *)destination + size);
}
static void patch_code(uint32_t *site, uint32_t instruction) {
    __atomic_store_n(site, instruction, __ATOMIC_RELEASE);
    __builtin___clear_cache((char *)site, (char *)(site + 1));
}
static int protect(uint64_t address, size_t size, int writable) {
    return mprotect((void *)(uintptr_t)address, size, PROT_READ | PROT_EXEC | (writable ? PROT_WRITE : 0));
}
static int write_guest(uint64_t address, const void *bytes, size_t size) {
    unsigned char *to = alias + (address - (uintptr_t)code);
    switch (size) {
    case 4: __atomic_store_n((uint32_t *)to, *(const uint32_t *)bytes, __ATOMIC_RELAXED); break;
    case 8: __atomic_store_n((uint64_t *)to, *(const uint64_t *)bytes, __ATOMIC_RELAXED); break;
    default: memcpy(to, bytes, size);
    }
    return 0;
}
static void lock(void) { pthread_mutex_lock(&engine_lock); }
static void unlock(void) { pthread_mutex_unlock(&engine_lock); }
static KernelTask *task_of(AArch64ThreadState *state) {
    (void)state;
    return NULL;
}
static __attribute__((noreturn)) void fatal(uint64_t pc, uint64_t address, int signal, const char *reason) {
    fprintf(stderr, "engine_sync: guest died at %#llx (%#llx), signal %d: %s\n", (unsigned long long)pc,
            (unsigned long long)address, signal, reason);
    _exit(1);
}

static const AArch64ShadowHost host = {
    .memory = &memory, .fixed_bias = &no_bias, .watch = 1,
    .allocate_code = allocate_code, .release_code = release_code, .write_code = write_code,
    .patch_code = patch_code, .protect = protect, .write_guest = write_guest,
    .lock = lock, .unlock = unlock, .task = task_of, .fatal = fatal,
};

// What the engine calls of a worker, and of core/, that these guests never reach.
static __attribute__((noreturn)) void unexpected(const char *what) {
    fprintf(stderr, "engine_sync: unexpected %s\n", what);
    _exit(2);
}
void kernel_lock_acquire(struct KernelTask *task, KernelLockClass cls) { (void)task, (void)cls, unexpected("lock"); }
void kernel_lock_release(struct KernelTask *task) { (void)task, unexpected("unlock"); }
void kernel_signal_deliver(KernelTask *task) { (void)task, unexpected("signal"); }
void kernel_signal_fault(KernelTask *task, int signal, int32_t code_, uint64_t address) {
    (void)task, (void)signal, (void)code_, (void)address, unexpected("fault signal");
}
void kernel_signal_park(KernelTask *task, GuestContext *regs) { (void)task, (void)regs, unexpected("park"); }
size_t exec_copy_out(const GuestMemory *m, const GuestRegion *r, GuestAddress dst, const void *src, size_t size) {
    (void)m, (void)r, (void)dst, (void)src, (void)size;
    unexpected("copy out");
    return 0;
}
int64_t kernel_clock_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

// A thread of guest code: its state, and where its system call (the end of each run) returns to.
typedef struct {
    AArch64ThreadState state;
    _Alignas(16) unsigned char dispatch_stack[1 << 16];
    _Alignas(16) unsigned char guest_stack[1 << 16]; // the fault handler's frame goes there
    jmp_buf back;
} GuestThread;

static _Thread_local GuestThread *current;

uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *state, uint64_t next_pc) {
    (void)next_pc;
    lock();
    aarch64_shadow_leave_locked(state);
    unlock();
    longjmp(current->back, 1);
}

// Runs guest code at `entry` with x1..x5 as given; returns its x0.
static uint64_t run(GuestThread *thread, uint64_t entry, uint64_t x1, uint64_t x2, uint64_t x3, uint64_t x5) {
    current = thread;
    AArch64ThreadState *state = &thread->state;
    state->saved_x[1] = x1, state->saved_x[2] = x2, state->saved_x[3] = x3, state->saved_x[5] = x5;
    state->dispatch_sp = thread->dispatch_stack + sizeof(thread->dispatch_stack);
    state->saved_sp = (uintptr_t)(thread->guest_stack + sizeof(thread->guest_stack));
    state->table_base = aarch64_shadow_table();
    if (!setjmp(thread->back)) {
        lock();
        uintptr_t shadow = aarch64_shadow_enter_locked(state, entry);
        unlock();
        if (!shadow) unexpected("entry");
        aarch64_shadow_enter_asm(state, shadow);
    }
    return state->saved_x[0];
}

// A write to a watched page, as a worker takes it.
static void on_fault(int signal, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    uint64_t address = (uintptr_t)info->si_addr;
    if (address - (uintptr_t)code >= CODE_BYTES) {
        fprintf(stderr, "engine_sync: fault at %#llx\n", (unsigned long long)address);
        _exit(3);
    }
    AArch64WriteFault fault = {.insn = *(const uint32_t *)(uintptr_t)uc->uc_mcontext.pc, .host_address = address};
    for (int i = 0; i < 31; ++i) fault.regs.x[i] = uc->uc_mcontext.regs[i];
    fault.regs.sp = uc->uc_mcontext.sp;
    lock();
    int result = aarch64_shadow_write_fault(address, &fault);
    unlock();
    if (result == AARCH64_WRITE_REPLAYED) {
        uc->uc_mcontext.pc += 4;
        if (fault.writeback >= 0) uc->uc_mcontext.regs[fault.writeback] = fault.writeback_value;
    } else if (result != AARCH64_WRITE_RETRY) {
        fprintf(stderr, "engine_sync: the guest's own fault at %#llx\n", (unsigned long long)address);
        _exit(3);
    }
    (void)signal;
}

// The engine's counts, from its statistics line.
typedef struct {
    uint64_t faults, protections, pages, trusts, distrusts, syncs;
} Counts;

static uint64_t field(const char *line, const char *name) {
    const char *at = strstr(line, name);
    return at ? strtoull(at + strlen(name), NULL, 10) : 0;
}

static Counts counts(void) {
    char line[1024];
    lock();
    aarch64_shadow_format_stats(line, sizeof(line));
    unlock();
    return (Counts){field(line, " rwx_write_faults="), field(line, " watch_protections="), field(line, "pages="),
                    field(line, " watch_trusts="), field(line, " watch_distrusts="), field(line, " watch_syncs=")};
}

static void report(const char *phase, Counts before, unsigned patches) {
    Counts after = counts();
    printf("%-34s %3u patches: %3llu write faults, %3llu protection changes, %3llu translations, %llu syncs\n",
           phase, patches, (unsigned long long)(after.faults - before.faults),
           (unsigned long long)(after.protections - before.protections),
           (unsigned long long)(after.pages - before.pages), (unsigned long long)(after.syncs - before.syncs));
}

static GuestThread main_thread, other_thread;

typedef struct {
    uint64_t function;
    unsigned first, last;
} CallerArgs;

static void *call_until(void *argument) {
    CallerArgs *args = argument;
    uint64_t seen = run(&other_thread, (uintptr_t)code + CALLER, 0, args->function, args->last, args->first);
    CHECK_EQ(seen, args->last);
    return NULL;
}

// One thread patches `function` from `first` + 1 to `last` (saying so or not) while another calls
// it until it returns `last`.
static void race(uint64_t function, unsigned first, unsigned last, uint64_t patcher) {
    run(&main_thread, (uintptr_t)code + patcher, movz_w0(first), function, 0, 0);
    CallerArgs args = {function, first, last};
    pthread_t thread;
    CHECK_EQ(pthread_create(&thread, NULL, call_until, &args), 0);
    for (unsigned value = first + 1; value <= last; ++value)
        CHECK_EQ(run(&main_thread, (uintptr_t)code + patcher, movz_w0(value), function, 0, 0), value);
    pthread_join(thread, NULL);
}

int main(void) {
    int fd = memfd_create("engine_sync", 0);
    if (fd < 0 || ftruncate(fd, CODE_BYTES)) unexpected("memfd");
    code = mmap(NULL, CODE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED, fd, 0);
    alias = mmap(NULL, CODE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (code == MAP_FAILED || alias == MAP_FAILED) unexpected("mapping");
    region = (GuestRegion){{(uintptr_t)code}, CODE_BYTES, GUEST_READ | GUEST_WRITE | GUEST_EXEC, {0, 0}, 0};
    memcpy(code + PATCH_SAY, patch_say, sizeof(patch_say));
    memcpy(code + PATCH_SILENT, patch_silent, sizeof(patch_silent));
    memcpy(code + SAY_ONLY, say_only, sizeof(say_only));
    memcpy(code + CALLER, caller, sizeof(caller));
    memcpy(code + SAY_KEEPS, say_keeps, sizeof(say_keeps));
    uint32_t function[] = {movz_w0(0), RET};
    memcpy(code + F_OFFSET, function, sizeof(function));
    memcpy(code + H_OFFSET, function, sizeof(function));
    memcpy(code + F_OTHER_LINE, function, sizeof(function));
    __builtin___clear_cache((char *)code, (char *)code + CODE_BYTES);

    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_NODEFER};
    sigaction(SIGSEGV, &action, NULL);
    aarch64_shadow_init(&host);
    uint64_t f = (uintptr_t)code + F_OFFSET, h = (uintptr_t)code + H_OFFSET;

    // An IC IVAU keeps the flags and the registers its code borrows; what it names goes at the
    // thread's next way out (here its system call).
    main_thread.state.saved_x[15] = 0x1515, main_thread.state.saved_x[16] = 0x1616, main_thread.state.saved_x[17] = h;
    Counts before = counts();
    run(&main_thread, (uintptr_t)code + SAY_KEEPS, 0, f, 0, 0);
    CHECK_EQ(main_thread.state.saved_x[15], 0x1515);
    CHECK_EQ(main_thread.state.saved_x[16], 0x1616);
    CHECK_EQ(main_thread.state.saved_x[17], h);
    CHECK_EQ(counts().syncs, before.syncs + 1);
    CHECK_EQ(main_thread.state.sync_hi, 0);

    // Trust: every patch of F said. The first is before F's page is watched (no fault), the next
    // SHADOW_WATCH_TRUST fault and are said; after them, none faults.
    Counts start = counts();
    for (unsigned value = 1; value <= SHADOW_WATCH_TRUST + 1; ++value)
        CHECK_EQ(run(&main_thread, (uintptr_t)code + PATCH_SAY, movz_w0(value), f, 0, 0), value);
    CHECK_EQ(counts().trusts, 1);
    report("said, until trusted", start, SHADOW_WATCH_TRUST + 1);
    Counts trusted = counts();
    for (unsigned value = 100; value < 100 + ROUNDS; ++value)
        CHECK_EQ(run(&main_thread, (uintptr_t)code + PATCH_SAY, movz_w0(value), f, 0, 0), value);
    CHECK_EQ(counts().faults, trusted.faults);
    report("said, trusted", trusted, ROUNDS);

    // Another thread calls F while it is patched, trusted.
    before = counts();
    race(f, 1000, 1000 + ROUNDS, PATCH_SAY);
    report("said, trusted, another thread", before, ROUNDS);

    // Never said: H's page stays watched, and every patch is seen.
    before = counts();
    for (unsigned value = 1; value <= ROUNDS; ++value)
        CHECK_EQ(run(&main_thread, (uintptr_t)code + PATCH_SILENT, movz_w0(value), h, 0, 0), value);
    CHECK_EQ(counts().trusts, 1);
    report("never said, watched", before, ROUNDS);
    before = counts();
    race(h, 2000, 2000 + ROUNDS, PATCH_SILENT);
    report("never said, watched, another thread", before, ROUNDS);

    // The way back: F changed without a word on its trusted page. Whatever F runs meanwhile (the
    // old code may, as on hardware), once the guest names other code of the page and the page is
    // due for an audit, the change is found, the page is watched again, and F is the new one.
    run(&main_thread, (uintptr_t)code + PATCH_SILENT, movz_w0(7), f, 0, 0);
    usleep((useconds_t)(2 * SHADOW_WATCH_AUDIT_NS / 1000));
    CHECK_EQ(run(&main_thread, (uintptr_t)code + SAY_ONLY, 0, f, (uintptr_t)code + F_OTHER_LINE, 0), 7);
    CHECK_EQ(counts().distrusts, 1);
    before = counts();
    for (unsigned value = 1; value <= ROUNDS; ++value)
        CHECK_EQ(run(&main_thread, (uintptr_t)code + PATCH_SILENT, movz_w0(value), f, 0, 0), value);
    CHECK(counts().faults - before.faults >= ROUNDS - 1);
    report("distrusted, never said, watched", before, ROUNDS);
    for (unsigned value = 1; value <= 2 * SHADOW_WATCH_TRUST; ++value)
        CHECK_EQ(run(&main_thread, (uintptr_t)code + PATCH_SAY, movz_w0(value), f, 0, 0), value);
    CHECK_EQ(counts().trusts, 1);

    char line[1024];
    aarch64_shadow_format_stats(line, sizeof(line));
    printf("%s\n", line);
    return check_result();
}
