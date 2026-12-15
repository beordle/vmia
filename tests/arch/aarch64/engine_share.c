// The AArch64 engine's shared translations (runtime/engine/shadow/aarch64.h, "Shared translations";
// share.h; refactor/27-shared-translations.md, section 15), end to end on an aarch64 CPU (run.sh runs
// it under qemu-aarch64): several engines of one host process, each a guest process in a window of
// its own (refactor/22-single-process.md, section 15), share the instance's banks, the first at
// their address and the others through views of them (the same code mapped again, with a header of
// the engine's own), as a worker's host gives them.
//
// - Two engines share: the first translates a program (a loop that calls a function in another unit
//   with BL and one in a third through a register) and publishes its units; the second, with the
//   same program mapped from the same file at the same guest address, translates nothing: it adopts
//   the units from the index, and runs the links the first wrote into shared code.
// - A fork child (aarch64_shadow_fork_space, x86_shadow_fork_space's counterpart) records nothing of
//   its own and adopts what its parent shares.
// - Code that changes: the first process makes its code writable, rewrites the called function and
//   makes it executable again (each change of memory reaches its engine, aarch64_shadow_invalidate):
//   it leaves sharing and runs its new code; the second process and the fork child still run the code
//   their memory holds, from the shared banks, and do not leave. A fork child of a process that left
//   shares nothing.
// - Two different programs at the same address (another file): the third process's units are its
//   own region's, translated anew, and it runs its own program.

#include "engine_tier.h"
#include "engine/shadow/aarch64.h"
#include "core/linux_errno.h"
#include "core/instance/object.h"
#include "core/mm/guest_window.h"
#include "check.h"
#include "engine_debugger.h"

#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef MREMAP_FIXED
#define MREMAP_FIXED 2
#endif

// ---- The guest's program: three units, every branch relative ------------------------------------

__asm__(
    "   .text\n"
    "   .balign 4096\n"
    "   .globl es_code\n   .hidden es_code\n"
    "es_code:\n"
    // x0 = the sum of 20 calls of es_f1 (BL) and es_f2 (BLR)
    "   stp x29, x30, [sp, #-16]!\n"
    "   mov x0, #0\n"
    "   mov x19, #20\n"
    "1: bl es_f1\n"
    "   adr x9, es_f2\n"
    "   blr x9\n"
    "   subs x19, x19, #1\n"
    "   b.ne 1b\n"
    "   ldp x29, x30, [sp], #16\n"
    "   svc #0\n"
    "   .balign 1024\n"
    "es_f1:\n"
    "   add x0, x0, #1\n"
    "   ret\n"
    "   .balign 1024\n"
    "es_f2:\n"
    "   add x0, x0, #2\n"
    "   ret\n"
    "   .balign 1024\n"
    "   .globl es_code_end\n   .hidden es_code_end\n"
    "es_code_end:\n");
extern const unsigned char es_code[], es_code_end[];

enum {
    PAGE = FN_PAGE_SIZE,
    CODE_BYTES = 16 << 10, STACK_BYTES = 64 << 10,
    F1 = 1024, // es_f1's offset
    ADD_1 = 0x91000400u, ADD_3 = 0x91000c00u, ADD_5 = 0x91001400u, // add x0, x0, #1, #3, #5
    ENGINES = 5,
};
static const uint64_t CODE = UINT64_C(0x40000000);
static const uint64_t STACK = UINT64_C(0x40100000);

// ---- The instance's shared banks, and views of them ----------------------------------------------

enum { BANK_COUNT = 1, BANKS_BYTES = BANK_COUNT * SHADOW_SHARED_BANK_BYTES };
static pthread_mutex_t area_lock = PTHREAD_MUTEX_INITIALIZER;
static void lock_area(void) { pthread_mutex_lock(&area_lock); }
static int try_lock_area(void) { return !pthread_mutex_trylock(&area_lock); }
static void unlock_area(void) { pthread_mutex_unlock(&area_lock); }
static int code_fd;
static void *area;

static __attribute__((noreturn)) void unexpected(const char *what) {
    fprintf(stderr, "engine_share: unexpected %s\n", what);
    _exit(2);
}

// The banks at a place of their own: each bank's header the engine's own (private), its code the
// instance's one copy (the memfd), readable, writable and executable as these tests' banks are.
static uintptr_t map_banks(void) {
    unsigned char *at = mmap(NULL, BANKS_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (at == MAP_FAILED) unexpected("banks' address space");
    for (size_t i = 0; i < BANK_COUNT; ++i) {
        unsigned char *bank = at + i * SHADOW_SHARED_BANK_BYTES;
        if (mmap(bank, SHADOW_SHARED_HEADER_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED ||
            mmap(bank + SHADOW_SHARED_HEADER_BYTES, SHADOW_SHARED_BANK_BYTES - SHADOW_SHARED_HEADER_BYTES,
                 PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED | MAP_FIXED, code_fd,
                 (off_t)(i * SHADOW_SHARED_BANK_BYTES + SHADOW_SHARED_HEADER_BYTES)) == MAP_FAILED)
            unexpected("a bank");
    }
    return (uintptr_t)at;
}

static ShadowSharedBanks banks[ENGINES];

// ---- Each engine's guest memory, in a window of its own ------------------------------------------

static uintptr_t host_reserve(uint64_t size, uint64_t alignment) {
    size_t span = (size_t)(size + alignment);
    unsigned char *reserved = mmap(NULL, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (reserved == MAP_FAILED) return 0;
    uintptr_t start = ((uintptr_t)reserved + alignment - 1) & ~(uintptr_t)(alignment - 1);
    if (start > (uintptr_t)reserved) munmap(reserved, start - (uintptr_t)reserved);
    unsigned char *end = (unsigned char *)start + size, *reserved_end = reserved + span;
    if (reserved_end > end) munmap(end, (size_t)(reserved_end - end));
    return start;
}
static int host_reserve_at(uintptr_t at, uint64_t size) {
    void *got = mmap((void *)at, (size_t)size, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (got == (void *)at) return 0;
    if (got != MAP_FAILED) munmap(got, (size_t)size);
    return -1;
}
static void *host_zeroed(uint64_t size) {
    void *p = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void host_make_page(uintptr_t at, size_t size, int64_t fill) {
    int64_t *fresh = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (fresh == MAP_FAILED) _exit(70);
    for (size_t i = 0; i < size / 8; ++i) fresh[i] = fill;
    if (mremap(fresh, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)at) == MAP_FAILED) _exit(70);
}
static void host_yield(void) { sched_yield(); }
static const GuestWindowHost window_host = {
    .reserve = host_reserve, .reserve_at = host_reserve_at, .zeroed = host_zeroed, .make_page = host_make_page,
    .yield = host_yield, .page_size = PAGE, .group_bytes = UINT64_C(1) << 30,
};

typedef struct {
    GuestWindowTables tables;
    GuestRegion regions[2];
    GuestMemory memory;
    AArch64ShadowHost host;
    AArch64ShadowSpace *engine;
} Process;
static Process processes[ENGINES];

static int map_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest, (void)context;
    return mmap(host, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
                   MAP_FAILED ? -1 : 0;
}

static unsigned char *host_of(Process *p, uint64_t guest) { return guest_memory_data(&p->memory, guest); }

// ---- The engines' host ---------------------------------------------------------------------------

static pthread_mutex_t engine_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t translated = PTHREAD_COND_INITIALIZER;
static const uintptr_t no_bias = 0;
static Process *running; // whose guest memory protect() means

static void *allocate_code(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void release_code(void *address, size_t size) { munmap(address, size); }
// The shared banks are written where they run: their code is one memfd in every view.
static void write_code(void *destination, const void *source, size_t size) {
    memcpy(destination, source, size);
    __builtin___clear_cache((char *)destination, (char *)destination + size);
}
static void patch_code(uint32_t *site, uint32_t instruction) {
    __atomic_store_n(site, instruction, __ATOMIC_RELEASE);
    __builtin___clear_cache((char *)site, (char *)(site + 1));
}
static int protect(uint64_t address, size_t size, int writable) {
    return mprotect(host_of(running, address), size, PROT_READ | (writable ? PROT_WRITE : 0));
}
static void lock(void) { pthread_mutex_lock(&engine_lock); }
static void unlock(void) { pthread_mutex_unlock(&engine_lock); }
static int trylock(void) { return !pthread_mutex_trylock(&engine_lock); }
static void wait_translated(void) { pthread_cond_wait(&translated, &engine_lock); }
static void wake_translated(void) { pthread_cond_broadcast(&translated); }
static KernelTask *task_of(AArch64ThreadState *state) {
    (void)state;
    return NULL;
}
static __attribute__((noreturn)) void fatal(uint64_t pc, uint64_t address, int signal, const char *reason) {
    fprintf(stderr, "engine_share: guest died at %#llx (%#llx), signal %d: %s\n", (unsigned long long)pc,
            (unsigned long long)address, signal, reason);
    _exit(1);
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
}
int64_t kernel_clock_monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}
int kernel_object_key(KernelObjects *view, KernelObjectId id, KernelObjectKey *out) {
    (void)view, (void)id, (void)out;
    return -LINUX_ENOENT;
}

static void on_host_fault(int signal, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    fprintf(stderr, "engine_share: fault %d at %#lx, pc %#lx\n", signal, (unsigned long)(uintptr_t)info->si_addr,
            (unsigned long)uc->uc_mcontext.pc);
    _exit(3);
}

// ---- Running guest code -----------------------------------------------------------------------

typedef struct {
    AArch64ThreadState state;
    _Alignas(16) unsigned char dispatch_stack[1 << 16];
    sigjmp_buf back;
} GuestThread;
static GuestThread thread;

uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *state, uint64_t next_pc) {
    (void)next_pc;
    lock();
    aarch64_shadow_leave_locked(state);
    unlock();
    siglongjmp(thread.back, 1);
}

// Runs the program in process `p` until its SVC: its x0.
static uint64_t run(Process *p) {
    AArch64ThreadState *state = &thread.state;
    memset(state, 0, sizeof(*state));
    state->dispatch_sp = thread.dispatch_stack + sizeof(thread.dispatch_stack);
    running = p;
    lock();
    aarch64_shadow_thread_attach(p->engine, state);
    unlock();
    aarch64_set_guest_sp(state, STACK + STACK_BYTES);
    if (!sigsetjmp(thread.back, 1)) {
        lock();
        uintptr_t shadow = aarch64_shadow_enter_locked(p->engine, state, CODE);
        unlock();
        if (!shadow) unexpected("entry");
        aarch64_shadow_enter_asm(state, shadow);
    }
    lock();
    aarch64_shadow_thread_exit(state);
    unlock();
    return state->saved_x[0];
}

// What a file the processes map their program from is (its stat), as a worker reports it.
static const ShadowFileIdentity program = {.dev = 8, .ino = 1234, .size = CODE_BYTES, .mtime_sec = 1, .ctime_sec = 2};
static const ShadowFileIdentity other_program = {.dev = 8, .ino = 1235, .size = CODE_BYTES, .mtime_sec = 1,
                                                 .ctime_sec = 2};

// Process `i`: its window, its memory (the program, `f1` its first function's ADD, and a stack), its
// engine on banks[i]; `file`, unless NULL, what its program is mapped from.
static Process *start(size_t i, uint32_t f1, const ShadowFileIdentity *file) {
    Process *p = &processes[i];
    if (guest_window_linear(&p->tables, &window_host, GUEST_WINDOW_ALIGN)) unexpected("window");
    p->memory = (GuestMemory){.page_size = PAGE, .window = &p->tables.view};
    p->regions[0] = (GuestRegion){.start = {CODE}, .size = CODE_BYTES, .permissions = GUEST_READ | GUEST_EXEC};
    p->regions[1] = (GuestRegion){.start = {STACK}, .size = STACK_BYTES, .permissions = GUEST_READ | GUEST_WRITE};
    for (int r = 0; r < 2; ++r)
        if (guest_window_each_piece(p->memory.window, p->regions[r].start.value, p->regions[r].size, map_piece, NULL))
            unexpected("guest memory");
    p->memory.regions = p->regions;
    p->memory.region_count = 2;
    memcpy(host_of(p, CODE), es_code, (size_t)(es_code_end - es_code));
    memcpy(host_of(p, CODE + F1), &f1, sizeof(f1));
    p->host = (AArch64ShadowHost){
        .memory = &p->memory, .fixed_bias = &no_bias, .watch = 1,
        .allocate_code = allocate_code, .release_code = release_code, .write_code = write_code,
        .patch_code = patch_code, .protect = protect,
        .lock = lock, .unlock = unlock, .trylock = trylock, .wait = wait_translated, .wake = wake_translated,
        .monotonic_ns = kernel_clock_monotonic_ns, // the test's clock is the host's (CLOCK_MONOTONIC)
        .task = task_of, .fatal = fatal, .window = p->memory.window, .shared = &banks[i],
    };
    lock();
    p->engine = aarch64_shadow_init(&p->host);
    if (!p->engine) unexpected("engine");
    if (file) aarch64_shadow_mapped_file(p->engine, CODE, CODE_BYTES, 0, file);
    unlock();
    return p;
}

static const ShadowShareStats *share_stats(Process *p) { return &aarch64_shadow_stats(p->engine)->share; }
static uint64_t translated_of(Process *p) { return aarch64_shadow_stats(p->engine)->translated_pages; }

static void print_stats(const char *name, Process *p) {
    char line[1024];
    lock();
    aarch64_shadow_format_stats(p->engine, line, sizeof(line));
    unlock();
    printf("%s: %s\n", name, line);
}

// The guest changes its code as a program does: mprotect to writable, a store, mprotect back; each
// change of its memory reaches its engine.
static void rewrite_f1(Process *p, uint32_t f1) {
    lock();
    p->regions[0].permissions = GUEST_READ | GUEST_WRITE | GUEST_EXEC;
    aarch64_shadow_invalidate(p->engine, CODE, CODE_BYTES);
    memcpy(host_of(p, CODE + F1), &f1, sizeof(f1));
    p->regions[0].permissions = GUEST_READ | GUEST_EXEC;
    aarch64_shadow_invalidate(p->engine, CODE, CODE_BYTES);
    unlock();
}

// The threaded tier shares no arrays yet (refactor/32-no-jit.md, M4): there the guests' results are
// checked, not what the engines shared.
#define SHARED(check)                                                                                        \
    do {                                                                                                     \
        if (!ENGINE_THREADED) check;                                                                         \
    } while (0)

int main(void) {
    engine_tier_start();
    static unsigned char alternate[1 << 16];
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof(alternate)};
    struct sigaction action = {.sa_sigaction = on_host_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    if (sigaltstack(&stack, NULL) || sigaction(SIGSEGV, &action, NULL) || sigaction(SIGBUS, &action, NULL))
        unexpected("signal setup");

    code_fd = memfd_create("engine_share", 0);
    if (code_fd < 0 || ftruncate(code_fd, BANKS_BYTES)) unexpected("memfd");
    area = mmap(NULL, sizeof(ShadowShareArea), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1,
                0);
    if (area == MAP_FAILED) unexpected("index");
    uintptr_t base = map_banks();
    for (size_t i = 0; i < ENGINES; ++i)
        banks[i] = (ShadowSharedBanks){
            .base = base, .count = BANK_COUNT, .view = i ? map_banks() : 0, .token = 77, .area = area,
            .area_bytes = sizeof(ShadowShareArea), .lock = lock_area, .try_lock = try_lock_area, .unlock = unlock_area,
        };

    // Two processes share: the second adopts the first's units and runs its links.
    Process *first = start(0, ADD_1, &program);
    CHECK_EQ(run(first), 60);
    SHARED(CHECK_EQ(share_stats(first)->shared_published, 3));
    SHARED(CHECK_EQ(translated_of(first), 3));
    CHECK_EQ(run(first), 60);
    Process *second = start(1, ADD_1, &program);
    CHECK_EQ(run(second), 60);
    SHARED(CHECK_EQ(translated_of(second), 0));
    SHARED(CHECK(share_stats(second)->shared_adopted >= 1));
    SHARED(CHECK_EQ(share_stats(second)->shared_published, 0));
    // A host pc in a unit the second process ran only through the first's links, of which it keeps
    // no record: found through the index (a safe point or a fault there).
    const ShadowShareEntry *f1_entry = ENGINE_THREADED ? NULL : shadow_share_find(area, 1, CODE + F1, 1, NULL);
    SHARED(CHECK(f1_entry != NULL));
    if (f1_entry) {
        uint64_t pc = 0;
        lock();
        int found = aarch64_shadow_find_exact(second->engine, banks[1].view + f1_entry->code, &pc, NULL);
        unlock();
        CHECK(found);
        CHECK_EQ(pc, CODE + F1);
        if (share_stats(second)->shared_adopted < 3) CHECK(share_stats(second)->shared_located >= 1);
    }

    // A fork child of the first, which records nothing itself.
    Process *child = start(2, ADD_1, NULL);
    lock();
    aarch64_shadow_fork_space(child->engine, first->engine);
    unlock();
    CHECK_EQ(run(child), 60);
    SHARED(CHECK_EQ(translated_of(child), 0));
    SHARED(CHECK(share_stats(child)->shared_adopted >= 1));

    // The first process changes its code: it leaves sharing, runs its new code; the others run theirs.
    rewrite_f1(first, ADD_5);
    SHARED(CHECK_EQ(share_stats(first)->shared_exits, 1));
    CHECK_EQ(run(first), 140);
    SHARED(CHECK(translated_of(first) > 3));
    SHARED(CHECK_EQ(share_stats(first)->shared_published, 3));
    CHECK_EQ(run(second), 60);
    CHECK_EQ(run(child), 60);
    SHARED(CHECK_EQ(share_stats(second)->shared_exits, 0));
    SHARED(CHECK_EQ(share_stats(child)->shared_exits, 0));
    SHARED(CHECK_EQ(translated_of(second), 0));
    SHARED(CHECK_EQ(translated_of(child), 0));

    // A fork child of the process that left: its memory holds the changed code, which the index's
    // translations are not of. It shares nothing, and runs that code.
    Process *late = start(3, ADD_5, NULL);
    lock();
    aarch64_shadow_fork_space(late->engine, first->engine);
    unlock();
    CHECK_EQ(run(late), 140);
    SHARED(CHECK_EQ(share_stats(late)->shared_adopted, 0));
    SHARED(CHECK_EQ(share_stats(late)->shared_published, 0));
    SHARED(CHECK_EQ(translated_of(late), 3));

    // Another program at the same address: its own region, translated anew, published.
    Process *other = start(4, ADD_3, &other_program);
    CHECK_EQ(run(other), 100);
    SHARED(CHECK_EQ(share_stats(other)->shared_adopted, 0));
    SHARED(CHECK_EQ(share_stats(other)->shared_published, 3));
    CHECK_EQ(run(second), 60);

    // A new program in the first process (execve): it shares again, from the index.
    rewrite_f1(first, ADD_1);
    lock();
    aarch64_shadow_reset(first->engine);
    aarch64_shadow_mapped_file(first->engine, CODE, CODE_BYTES, 0, &program);
    unlock();
    uint64_t before = translated_of(first);
    CHECK_EQ(run(first), 60);
    SHARED(CHECK_EQ(translated_of(first), before));
    SHARED(CHECK(share_stats(first)->shared_adopted >= 1));

    print_stats("first", first);
    print_stats("second", second);
    print_stats("child", child);
    print_stats("late", late);
    print_stats("other", other);
    if (check_failures) return check_result();
    printf("engine_share: two engines share, a fork child adopts, a change leaves, another program at the same "
           "address\n");
    return 0;
}
