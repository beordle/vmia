// The AArch64 engine in a guest window (engine/shadow/aarch64.h, AArch64ShadowHost.window;
// arch/window.h; refactor/22-single-process.md, sections 13 and 14), end to end on an aarch64 CPU
// (run.sh runs it under qemu-aarch64): the same guest programs, at the same guest addresses, run
// through the whole engine without a window (guest memory at the guest's own addresses on the
// host) and in each window mode, the windows made by core/mm/guest_window.c on a host of this
// test's (as a worker's window provider gives them): a linear one of 64 GiB, one of 4 GiB (whose
// code keeps the low 32 bits of each address), and chunked windows with 16 MiB and 1 TiB chunks.
// Every run must end alike: the same registers (SP the guest's, from the host address translated code keeps
// it at), the same guest memory, and the same faults at the same guest addresses, with the same
// registers there.
//
// The programs: a loop of post-indexed loads and stores; recursive calls with frames on the stack
// (BL, RET, STP/LDP on SP, x29 its value); indirect calls through a table of guest code addresses
// in guest memory to functions on another page that read SP as a value, store it, and use the
// stack for SIMD pairs and structures; SP set from values (AND, MOV) and read (MOV, CMP), LDR
// literal and ADR; exclusives, acquire and release, LSE atomics (emulated on a CPU without them)
// and pairs; code that rewrites code the guest can write (the engine's write watch, through the
// window) with and without being told by IC IVAU; and faults: loads, pairs with writeback, SIMD
// structures and exclusives of a hole in the guest's memory, a store to its code, and, but in the
// linear windows (which do not hold it), a load far beyond them, where a chunked window has no
// chunk. A fault goes as a worker takes it: the host's handler defers it (aarch64_shadow_defer_fault)
// and steers the thread to the async trampoline, the engine computes its guest address at the safe
// point (aarch64_shadow_fault_address) and hands it to AArch64ShadowHost.safe_point.
//
// Then what only a chunked window does: a load at an address of a chunk without a slot faults
// there, even where the host has memory at that very address.

#include "engine_tier.h"
#include "engine/shadow/aarch64.h"
#include "arch/aarch64/insn_isa.h"
#include "core/linux_errno.h"
#include "core/instance/object.h"
#include "core/mm/guest_window.h"
#include "check.h"
#include "engine_debugger.h"

#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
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

// ---- The guest's programs (copied into its code region; every branch is relative) -------------

__asm__(
    "   .text\n"
    "   .arch armv8.1-a\n"
    "   .balign 4096\n"
    "   .globl ew_code\n   .hidden ew_code\n"
    "ew_code:\n"
    // x0 = the array, x1 = how many: x0 = their sum, each replaced with the sum so far
    "   .globl ew_sum\n   .hidden ew_sum\n"
    "ew_sum:\n"
    "   mov x3, #0\n"
    "1: ldr x2, [x0], #8\n"
    "   add x3, x3, x2\n"
    "   stur x3, [x0, #-8]\n"
    "   subs x1, x1, #1\n"
    "   b.ne 1b\n"
    "   mov x0, x3\n"
    "   svc #0\n"
    // x0 = n: x0 = fib(n), recursively, with frames on the stack; x4 = SP at the end
    "   .globl ew_fib\n   .hidden ew_fib\n"
    "ew_fib:\n"
    "   bl 2f\n"
    "   mov x4, sp\n"
    "   svc #0\n"
    "2: stp x29, x30, [sp, #-32]!\n"
    "   mov x29, sp\n"
    "   str x19, [sp, #16]\n"
    "   mov x19, x0\n"
    "   cmp x0, #2\n"
    "   b.lo 3f\n"
    "   sub x0, x19, #1\n"
    "   bl 2b\n"
    "   str x0, [x29, #24]\n"
    "   sub x0, x19, #2\n"
    "   bl 2b\n"
    "   ldr x2, [x29, #24]\n"
    "   add x0, x0, x2\n"
    "3: ldr x19, [sp, #16]\n"
    "   ldp x29, x30, [sp], #32\n"
    "   ret\n"
    // x0 = a table of 4 function addresses, x1 = their data: calls each with x0 = the data
    "   .globl ew_calls\n   .hidden ew_calls\n"
    "ew_calls:\n"
    "   stp x29, x30, [sp, #-16]!\n"
    "   mov x29, sp\n"
    "   mov x20, x0\n"
    "   mov x21, #0\n"
    "   mov x22, x1\n"
    "4: ldr x9, [x20, x21, lsl #3]\n"
    "   mov x0, x22\n"
    "   blr x9\n"
    "   add x21, x21, #1\n"
    "   cmp x21, #4\n"
    "   b.ne 4b\n"
    "   ldp x29, x30, [sp], #16\n"
    "   svc #0\n"
    // Literal loads and SP as a value, then a post-indexed LDR with a misaligned SP.
    "   .globl ew_sp\n   .hidden ew_sp\n"
    "ew_sp:\n"
    "   ldr x14, 5f\n"
    "   adr x15, 5f\n"
    "   ldr w16, 5f\n"
    "   mov x9, sp\n"
    "   sub x10, x9, #4096\n"
    "   and sp, x10, #0xffffffffffffff00\n"
    "   str x9, [sp, #8]!\n"
    "   .globl ew_sp_fault\n   .hidden ew_sp_fault\n"
    "ew_sp_fault: ldr x11, [sp], #8\n"
    "   mov x12, sp\n"
    "   cmp sp, x9\n"
    "   cset x13, lo\n"
    "   add sp, x9, #0\n"
    "   svc #0\n"
    "   .balign 8\n"
    "5: .quad 0x1122334455667788\n"
    "   .globl ew_tagged_sp\n   .hidden ew_tagged_sp\n"
    "ew_tagged_sp:\n"
    "   sub x9, sp, #64\n"
    "   orr x9, x9, #0x8000000000000000\n"
    "   mov sp, x9\n"
    "   stp x0, xzr, [sp, #-16]!\n"
    "   ldp x10, x11, [sp], #16\n"
    "   mov x12, sp\n"
    "   svc #0\n"
    // x0 = data, 16-byte aligned: exclusives, acquire and release, LSE atomics, a pair
    "   .globl ew_atomic\n   .hidden ew_atomic\n"
    "ew_atomic:\n"
    "6: ldxr x2, [x0]\n"
    "   add x2, x2, #5\n"
    "   stxr w3, x2, [x0]\n"
    "   cbnz w3, 6b\n"
    "7: ldaxr x4, [x0]\n"
    "   add x4, x4, #1\n"
    "   stlxr w5, x4, [x0]\n"
    "   cbnz w5, 7b\n"
    "   mov x6, #3\n"
    "   ldadd x6, x7, [x0]\n"
    "   mov x8, #77\n"
    "   swp x8, x9, [x0]\n"
    "   mov x10, x8\n"
    "   mov x11, #99\n"
    "   cas x10, x11, [x0]\n"
    "   add x12, x0, #16\n"
    "8: ldaxp x13, x14, [x12]\n"
    "   add x13, x13, #1\n"
    "   stlxp w15, x13, x14, [x12]\n"
    "   cbnz w15, 8b\n"
    "   ldar x16, [x0]\n"
    "   stlr x16, [x12]\n"
    "   svc #0\n"
    // x0 = code the guest can write, x1 = an instruction: stores it there and calls it, told
    "   .globl ew_smc_told\n   .hidden ew_smc_told\n"
    "ew_smc_told:\n"
    "   str w1, [x0]\n"
    "   dc cvau, x0\n"
    "   dsb ish\n"
    "   ic ivau, x0\n"
    "   dsb ish\n"
    "   isb\n"
    "   blr x0\n"
    "   svc #0\n"
    // the same, untold: the write watch drops the translation
    "   .globl ew_smc\n   .hidden ew_smc\n"
    "ew_smc:\n"
    "   str w1, [x0]\n"
    "   blr x0\n"
    "   svc #0\n"
    // faults at x1
    "   .globl ew_load\n   .hidden ew_load\n"
    "ew_load:\n"
    "   mov x2, #1\n"
    "   ldr x0, [x1]\n"
    "   svc #0\n"
    "   .globl ew_pair\n   .hidden ew_pair\n"
    "ew_pair:\n"
    "   mov x5, x1\n"
    "   ldp x2, x3, [x1, #16]!\n"
    "   svc #0\n"
    "   .globl ew_store\n   .hidden ew_store\n"
    "ew_store:\n"
    "   mov x2, #7\n"
    "   str x2, [x1, #8]\n"
    "   svc #0\n"
    "   .globl ew_vector\n   .hidden ew_vector\n"
    "ew_vector:\n"
    "   ld1 {v0.16b, v1.16b}, [x1], #32\n"
    "   svc #0\n"
    "   .globl ew_exclusive\n   .hidden ew_exclusive\n"
    "ew_exclusive:\n"
    "   ldxr x2, [x1]\n"
    "   svc #0\n"
    // the functions ew_calls calls, on a page of their own: x0 = their data
    "   .balign 4096\n"
    "   .globl ew_f0\n   .hidden ew_f0\n"
    "ew_f0:\n"
    "   ldr x2, [x0]\n"
    "   add x2, x2, #1\n"
    "   str x2, [x0]\n"
    "   ret\n"
    "   .globl ew_f1\n   .hidden ew_f1\n"
    "ew_f1:\n"
    "   ldp x2, x3, [x0, #16]\n"
    "   add x2, x2, x3\n"
    "   stp x3, x2, [x0, #16]\n"
    "   ret\n"
    "   .globl ew_f2\n   .hidden ew_f2\n"
    "ew_f2:\n"
    "   mov x2, sp\n"
    "   str x2, [x0, #32]\n"
    "   sub x3, sp, x0\n"
    "   str x3, [x0, #40]\n"
    "   ret\n"
    "   .globl ew_f3\n   .hidden ew_f3\n"
    "ew_f3:\n"
    "   sub sp, sp, #64\n"
    "   ldp q0, q1, [x0, #64]\n"
    "   stp q0, q1, [sp]\n"
    "   ld1 {v2.16b, v3.16b}, [sp]\n"
    "   add x4, x0, #128\n"
    "   st1 {v2.16b, v3.16b}, [x4], #32\n"
    "   str x4, [x0, #48]\n"
    "   add sp, sp, #64\n"
    "   ret\n"
    "   .globl ew_code_end\n   .hidden ew_code_end\n"
    "ew_code_end:\n"
    "   .balign 4096\n");

extern const unsigned char ew_code[], ew_code_end[], ew_sum[], ew_fib[], ew_calls[], ew_sp[], ew_sp_fault[], ew_tagged_sp[], ew_atomic[],
    ew_smc_told[], ew_smc[], ew_load[], ew_pair[], ew_store[], ew_vector[], ew_exclusive[], ew_f0[], ew_f1[],
    ew_f2[], ew_f3[];

// ---- The guest's memory, at the same guest addresses in every mode ----------------------------

enum {
    PAGE = FN_PAGE_SIZE,
    CODE_BYTES = 64 << 10, WCODE_BYTES = 16 << 10, DATA_BYTES = 64 << 10, STACK_BYTES = 64 << 10,
    HIGH_BYTES = 64 << 10,
    CHUNK_SHIFT = 24, MAX_CHUNK_SHIFT = 40,
};
static const uint64_t CODE = UINT64_C(0x40000000);  // read and run
static const uint64_t WCODE = UINT64_C(0x40010000); // read, write and run
static const uint64_t DATA = UINT64_C(0x40020000);
static const uint64_t HOLE = UINT64_C(0x40030000);  // nothing
static const uint64_t STACK = UINT64_C(0x40040000);
static const uint64_t HIGH = UINT64_C(0x800000000);    // 32 GiB: beyond the 4 GiB window and the chunked arena
static const uint64_t FAR = UINT64_C(0x500000000000);  // beyond the linear windows; no chunk
static const uint64_t HOST_ONLY = UINT64_C(0x600000000000); // the host's memory, no chunk of the guest's
static const uint64_t LINEAR_BYTES = UINT64_C(64) << 30, ARENA_BYTES = UINT64_C(2) << 30;

typedef enum { NORMAL, LINEAR, LINEAR_4G, CHUNKED, CHUNKED_40, MODES } Mode;
static const char *const mode_names[MODES] = {
    "normal", "linear", "linear 4 GiB", "chunked (shift 24)", "chunked (shift 40)",
};

static GuestRegion regions[5];
static GuestMemory memory = {.page_size = PAGE};
static GuestWindowTables tables;
static Mode mode;

// What core/mm/guest_window.c asks of a host: this test's, on Linux (host/linux/window_memory.c's).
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
static void host_release(uintptr_t at, uint64_t size) { munmap((void *)at, (size_t)size); }
static const GuestWindowHost window_host = {
    .reserve = host_reserve, .reserve_at = host_reserve_at, .zeroed = host_zeroed, .make_page = host_make_page,
    .yield = host_yield, .release = host_release, .page_size = PAGE, .group_bytes = UINT64_C(1) << 30,
};

static __attribute__((noreturn)) void unexpected(const char *what) {
    fprintf(stderr, "engine_window (%s): unexpected %s\n", mode_names[mode], what);
    _exit(2);
}

static int map_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    (void)guest, (void)context;
    return mmap(host, (size_t)size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
                   MAP_FAILED ? -1 : 0;
}

// Guest memory [guest, guest + size), zero, readable and writable on the host.
static void map_guest(uint64_t guest, uint64_t size) {
    if (!memory.window) {
        if (mmap((void *)(uintptr_t)guest, (size_t)size, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != (void *)(uintptr_t)guest)
            unexpected("guest mapping");
        return;
    }
    if (guest_window_give_slots(&tables, guest, size) ||
        guest_window_each_piece(memory.window, guest, size, map_piece, NULL))
        unexpected("window mapping");
}

static void unmap_guest(uint64_t guest, uint64_t size) {
    if (!memory.window) munmap((void *)(uintptr_t)guest, (size_t)size);
}

static unsigned char *host_of(uint64_t guest) { return guest_memory_data(&memory, guest); }

static uint64_t code_at(const unsigned char *label) { return CODE + (uint64_t)(label - ew_code); }

// ---- The engine's host ------------------------------------------------------------------------

static pthread_mutex_t engine_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t translated = PTHREAD_COND_INITIALIZER;
static const uintptr_t no_bias = 0;
static GuestCpuModel host_cpu, lse_cpu;
static GuestIsaPolicy enforce_lse;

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
// Guest pages read-only or writable again, where the window has them.
static int protect(uint64_t address, size_t size, int writable) {
    return mprotect(host_of(address), size, PROT_READ | (writable ? PROT_WRITE : 0));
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
    fprintf(stderr, "engine_window (%s): guest died at %#llx (%#llx), signal %d: %s\n", mode_names[mode],
            (unsigned long long)pc, (unsigned long long)address, signal, reason);
    _exit(1);
}
static void on_safe_point(AArch64ThreadState *state, GuestContext *regs, const KernelGuestFault *fault);

static AArch64ShadowHost host = {
    .memory = &memory, .fixed_bias = &no_bias, .cpu = &lse_cpu, .isa = &enforce_lse, .watch = 1,
    .allocate_code = allocate_code, .release_code = release_code, .write_code = write_code,
    .patch_code = patch_code, .protect = protect,
    .lock = lock, .unlock = unlock, .trylock = trylock, .wait = wait_translated, .wake = wake_translated,
    .monotonic_ns = kernel_clock_monotonic_ns, // the test's clock is the host's (CLOCK_MONOTONIC)
    .task = task_of, .fatal = fatal, .safe_point = on_safe_point,
};

// What the engine calls of core/, which these guests never reach.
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

// ---- Running guest code -----------------------------------------------------------------------

enum { STOPPED_SVC = 1, STOPPED_FAULT = 2 };

typedef struct {
    int stopped, signal, signal_code;
    uint64_t address, pc, x[31], sp, nzcv, data_sum, high_sum;
    uint64_t context_sp; // SP as the engine hands it to the kernel (aarch64_shadow_save_context)
} Outcome;

typedef struct {
    AArch64ThreadState state; // first: the engine's state is the thread's
    _Alignas(16) unsigned char dispatch_stack[1 << 16];
    sigjmp_buf back;
    Outcome *out;
} GuestThread;

static AArch64ShadowSpace *engine;
static GuestThread thread;

// The registers as the engine hands them to the kernel at its boundary, and back: SP the guest's
// (aarch64_shadow_save_context), the state's own again (aarch64_shadow_load_context).
static void through_context(AArch64ThreadState *state, uint64_t pc) {
    GuestContext regs;
    uint64_t saved_sp = state->saved_sp;
    aarch64_shadow_save_context(&regs, state, pc);
    thread.out->context_sp = regs.sp;
    aarch64_shadow_load_context(state, &regs);
    CHECK_EQ(state->saved_sp, saved_sp);
}

uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *state, uint64_t next_pc) {
    through_context(state, next_pc);
    lock();
    aarch64_shadow_leave_locked(state);
    unlock();
    thread.out->pc = next_pc;
    siglongjmp(thread.back, STOPPED_SVC);
}

// AArch64ShadowHost.safe_point: where a worker raises the signal, at the guest's address; this test
// ends the run there, with the registers the thread has at the faulting instruction. No lock is
// held.
static void on_safe_point(AArch64ThreadState *state, GuestContext *regs, const KernelGuestFault *fault) {
    if (!fault) unexpected("safe point");
    through_context(state, regs->pc);
    thread.out->pc = regs->pc;
    thread.out->signal = fault->signal;
    thread.out->signal_code = fault->code;
    thread.out->address = fault->address;
    siglongjmp(thread.back, STOPPED_FAULT);
}

// QEMU's software CPU can omit SP alignment faults. Check the host so its JIT result is only
// used as an alignment oracle where the host enforces it. The threaded check always runs.
extern void probe_sp_alignment(void);
extern const unsigned char probe_sp_fault[], probe_sp_resume[];
__asm__(".text\n.globl probe_sp_alignment, probe_sp_fault, probe_sp_resume\n"
        "probe_sp_alignment:\n"
        "   sub sp, sp, #16\n"
        "   mov x9, sp\n"
        "   str x9, [sp, #8]!\n"
        "probe_sp_fault: ldr x11, [sp], #8\n"
        "probe_sp_resume: mov sp, x9\n"
        "   add sp, sp, #16\n"
        "   ret\n");
static volatile sig_atomic_t host_checks_sp;

// The host's fault handler, as a worker's: a page of a chunked window's tables made, a write to a
// page the engine watches (at the guest's address), or the guest's fault, deferred to the safe point.
static void on_host_fault(int signal, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    uintptr_t address = (uintptr_t)info->si_addr, pc = (uintptr_t)uc->uc_mcontext.pc;
    if (signal == SIGBUS && pc == (uintptr_t)probe_sp_fault) {
        host_checks_sp = 1;
        uc->uc_mcontext.pc = (uintptr_t)probe_sp_resume;
        return;
    }
    if (memory.window && guest_window_table_fault(&tables, address)) return;
    uint64_t guest_pc;
    if (!aarch64_shadow_find(engine, pc, &guest_pc)) {
        fprintf(stderr, "engine_window (%s): fault at %#lx outside translated code (pc %#lx)\n", mode_names[mode],
                (unsigned long)address, (unsigned long)pc);
        _exit(3);
    }
    const GuestWindow *window = memory.window;
    uint64_t guest = window && guest_window_holds(window, address) ? guest_window_guest(window, address) : address;
    if (signal == SIGSEGV) {
        lock();
        int written = aarch64_shadow_write_fault(engine, guest, NULL);
        unlock();
        if (written) return; // the store again, on a page writable again
    }
    aarch64_shadow_defer_fault(&thread.state, signal, info->si_code, address);
    thread.state.trap_arg = guest_pc;
    uc->uc_mcontext.pc = (uintptr_t)aarch64_shadow_async_signal_trampoline;
}

static uint64_t sum_of(uint64_t guest, size_t size) {
    const uint64_t *words = (const uint64_t *)host_of(guest);
    uint64_t sum = 0;
    for (size_t i = 0; i < size / 8; ++i) sum = sum * 1099511628211u + words[i];
    return sum;
}

// Runs the guest from `entry` with x0..x2 as given, the rest of the registers from a pattern and SP
// at the stack's top, until its SVC or its fault.
static void run(uint64_t entry, uint64_t x0, uint64_t x1, uint64_t x2, Outcome *out) {
    AArch64ThreadState *state = &thread.state;
    memset(out, 0, sizeof(*out));
    thread.out = out;
    for (int n = 0; n < 31; ++n) state->saved_x[n] = UINT64_C(0x5100000000) + (uint64_t)n * 0x1111;
    state->virt_x[0] = 18, state->virt_x[1] = 26, state->virt_x[2] = 27, state->virt_x[3] = 28;
    state->saved_x[0] = x0, state->saved_x[1] = x1, state->saved_x[2] = x2;
    state->saved_nzcv = 0;
    memset(state->saved_v, 0x5a, sizeof(state->saved_v));
    aarch64_set_guest_sp(state, STACK + STACK_BYTES);
    int stopped = sigsetjmp(thread.back, 1);
    if (!stopped) {
        lock();
        uintptr_t shadow = aarch64_shadow_enter_locked(engine, state, entry);
        unlock();
        if (!shadow) unexpected("entry");
        aarch64_shadow_enter_asm(state, shadow);
    }
    out->stopped = stopped;
    for (int n = 0; n < 31; ++n) out->x[n] = state->saved_x[n];
    out->x[18] = state->virt_x[0], out->x[26] = state->virt_x[1];
    out->x[27] = state->virt_x[2], out->x[28] = state->virt_x[3];
    out->sp = aarch64_guest_sp(state);
    CHECK_EQ(out->context_sp, out->sp);
    out->nzcv = state->saved_nzcv;
    out->data_sum = sum_of(DATA, DATA_BYTES);
    out->high_sum = mode == LINEAR_4G ? 0 : sum_of(HIGH, HIGH_BYTES);
}

// ---- The cases ----------------------------------------------------------------------------------

enum { NO_4G = 1, NO_LINEAR = 2 }; // modes whose window does not hold the case's addresses
typedef struct {
    const char *name;
    const unsigned char *entry;
    uint64_t x0, x1, x2;
    unsigned skip;
} Case;

static Case cases[32];
static size_t case_count;
static Outcome outcomes[MODES][32];

static uint32_t movz_x0(unsigned value) { return 0xd2800000u | (value & 0xffffu) << 5; }

static void add(const char *name, const unsigned char *entry, uint64_t x0, uint64_t x1, uint64_t x2, unsigned skip) {
    cases[case_count++] = (Case){name, entry, x0, x1, x2, skip};
}

static void make_cases(void) {
    add("sum", ew_sum, DATA, 64, 0, 0);
    add("sum, high", ew_sum, HIGH, 128, 0, NO_4G);
    add("fib", ew_fib, 15, 0, 0, 0);
    add("indirect calls", ew_calls, DATA + 0x1000, DATA + 0x2000, 0, 0);
    add("indirect calls, high data", ew_calls, DATA + 0x1000, HIGH + 0x2000, 0, NO_4G);
    add("SP as a value", ew_sp, 0, 0, 0, 0);
    add("atomics", ew_atomic, DATA + 0x3000, 0, 0, 0);
    add("atomics, high", ew_atomic, HIGH + 0x3000, 0, 0, NO_4G);
    for (unsigned i = 1; i <= 3; ++i) add("rewritten code, told", ew_smc_told, WCODE, movz_x0(100 + i), 0, 0);
    for (unsigned i = 1; i <= 3; ++i) add("rewritten code, untold", ew_smc, WCODE + 0x1000, movz_x0(200 + i), 0, 0);
    add("load of a hole", ew_load, 0, HOLE + 8, 0, 0);
    add("pair of a hole, pre-indexed", ew_pair, 0, HOLE + 0x100, 0, 0);
    add("store to code", ew_store, 0, CODE, 0, 0);
    add("structure of a hole", ew_vector, 0, HOLE + 0x200, 0, 0);
    add("exclusive of a hole", ew_exclusive, 0, HOLE + 0x300, 0, 0);
    add("load far beyond", ew_load, 0, FAR + 0x40, 0, NO_4G | NO_LINEAR);
    add("pair far beyond", ew_pair, 0, FAR + 0x80, 0, NO_4G | NO_LINEAR);
    add("structure far beyond", ew_vector, 0, FAR + 0xc0, 0, NO_4G | NO_LINEAR);
}

static int skipped(const Case *c, Mode m) {
    return ((c->skip & NO_4G) && m == LINEAR_4G) || ((c->skip & NO_LINEAR) && (m == LINEAR || m == LINEAR_4G));
}

// The guest's memory of mode `m`: its window, its regions, its code and data.
static void set_up(Mode m) {
    mode = m;
    memory.window = NULL;
    if (m == LINEAR || m == LINEAR_4G) {
        if (guest_window_linear(&tables, &window_host, m == LINEAR ? LINEAR_BYTES : GUEST_WINDOW_ALIGN))
            unexpected("linear window");
        memory.window = &tables.view;
    } else if (m == CHUNKED || m == CHUNKED_40) {
        unsigned shift = m == CHUNKED ? CHUNK_SHIFT : MAX_CHUNK_SHIFT;
        if (guest_window_chunked_init(&tables, &window_host, shift, ARENA_BYTES)) unexpected("chunked window");
        memory.window = &tables.view;
    }
    size_t count = 0;
    regions[count++] = (GuestRegion){.start = {CODE}, .size = CODE_BYTES, .permissions = GUEST_READ | GUEST_EXEC};
    regions[count++] = (GuestRegion){.start = {WCODE}, .size = WCODE_BYTES, .permissions = GUEST_READ | GUEST_WRITE | GUEST_EXEC};
    regions[count++] = (GuestRegion){.start = {DATA}, .size = DATA_BYTES, .permissions = GUEST_READ | GUEST_WRITE};
    regions[count++] = (GuestRegion){.start = {STACK}, .size = STACK_BYTES, .permissions = GUEST_READ | GUEST_WRITE};
    if (m != LINEAR_4G) regions[count++] = (GuestRegion){.start = {HIGH}, .size = HIGH_BYTES, .permissions = GUEST_READ | GUEST_WRITE};
    for (size_t i = 0; i < count; ++i) map_guest(regions[i].start.value, regions[i].size);
    memory.regions = regions;
    memory.region_count = count;

    if ((size_t)(ew_code_end - ew_code) > CODE_BYTES) unexpected("code size");
    memcpy(host_of(CODE), ew_code, (size_t)(ew_code_end - ew_code));
    for (uint64_t at = 0; at < WCODE_BYTES; at += 8) { // movz x0, #1; ret
        uint32_t pair[2] = {movz_x0(1), 0xd65f03c0u};
        memcpy(host_of(WCODE + at), pair, sizeof(pair));
    }
    for (uint64_t at = 0; at < DATA_BYTES; at += 8) *(uint64_t *)host_of(DATA + at) = at * 0x9e3779b97f4a7c15u;
    if (m != LINEAR_4G)
        for (uint64_t at = 0; at < HIGH_BYTES; at += 8) *(uint64_t *)host_of(HIGH + at) = at * 0x94d049bb133111ebu + 1;
    const unsigned char *functions[4] = {ew_f0, ew_f1, ew_f2, ew_f3};
    for (int i = 0; i < 4; ++i) *(uint64_t *)host_of(DATA + 0x1000 + 8 * (uint64_t)i) = code_at(functions[i]);
    if (mprotect(host_of(CODE), CODE_BYTES, PROT_READ)) unexpected("code protection");

    host.window = memory.window;
    if (!(engine = aarch64_shadow_init(&host))) unexpected("engine");
    memset(&thread.state, 0, sizeof(thread.state));
    thread.state.dispatch_sp = thread.dispatch_stack + sizeof(thread.dispatch_stack);
    aarch64_shadow_thread_attach(engine, &thread.state);
    if (m != NORMAL) {
        CHECK(thread.state.window == memory.window);
        CHECK_EQ(thread.state.fixed_bias, tables.view.delta ? (uintptr_t)tables.view.delta : tables.view.base);
    }
}

// The normal mode's memory goes again (its addresses are the host's), so that the windows' guest
// addresses are free of it, as they need not be.
static void tear_down_normal(void) {
    for (size_t i = 0; i < memory.region_count; ++i) unmap_guest(regions[i].start.value, regions[i].size);
}

static void check_sp_case(const Outcome *out, int threaded) {
    CHECK_EQ(out->x[14], 0x1122334455667788); // the literal
    if (!threaded && !host_checks_sp) {
        CHECK_EQ(out->stopped, STOPPED_SVC);
        return;
    }
    CHECK_EQ(out->stopped, STOPPED_FAULT);
    CHECK_EQ(out->signal, SIGBUS);
    CHECK_EQ(out->signal_code, BUS_ADRALN);
    CHECK_EQ(out->pc, code_at(ew_sp_fault));
    CHECK_EQ(out->sp, STACK + STACK_BYTES - 4096 + 8);
    CHECK_EQ(out->address, out->sp);
}

static void report(const Case *c, const char *what, const Outcome *a, const Outcome *b) {
    fprintf(stderr, "%s, %s: %s (stopped %d/%d, signal %d/%d, address %#llx/%#llx)\n", mode_names[mode], c->name,
            what, a->stopped, b->stopped, a->signal, b->signal, (unsigned long long)a->address,
            (unsigned long long)b->address);
    ++check_failures;
}

static void compare(const Case *c, const Outcome *a, const Outcome *b) {
    if (a->stopped != b->stopped || a->signal != b->signal || a->address != b->address) {
        report(c, "stopped differently", a, b);
        return;
    }
    if (a->data_sum != b->data_sum || (mode != LINEAR_4G && a->high_sum != b->high_sum)) report(c, "memory differs", a, b);
    if ((a->stopped == STOPPED_SVC && a->pc != b->pc) || a->sp != b->sp || a->nzcv != b->nzcv)
        report(c, "pc, sp or nzcv differ", a, b);
    for (int n = 0; n < 31; ++n)
        if (a->x[n] != b->x[n]) {
            fprintf(stderr, "    x%d %#llx / %#llx\n", n, (unsigned long long)a->x[n], (unsigned long long)b->x[n]);
            report(c, "registers differ", a, b);
            break;
        }
}

// A chunked window's access of a chunk without a slot faults, even where the host has memory at the
// guest's address itself (a host whose CPU ignores the top byte of an address must not reach it).
static void test_host_only(void) {
    unsigned char *mine = mmap((void *)(uintptr_t)HOST_ONLY, PAGE, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (mine != (void *)(uintptr_t)HOST_ONLY) unexpected("the host's page");
    memset(mine, 0x77, PAGE);
    Outcome out;
    run(code_at(ew_load), 0, HOST_ONLY + 8, 0, &out);
    CHECK_EQ(out.stopped, STOPPED_FAULT);
    CHECK_EQ(out.signal, SIGSEGV);
    CHECK_EQ(out.address, HOST_ONLY + 8);
    CHECK_EQ(out.x[0], 0); // the load's register as it was
    CHECK_EQ(out.x[2], 1); // the instruction before it done
    munmap(mine, PAGE);
}

// The last valid chunk is readable through a tagged pointer, but tag bits must not hide
// either the first bit beyond the window's limit or bit 55.
static void test_chunk_edge(void) {
    const uint64_t limit = UINT64_C(1) << GUEST_WINDOW_ADDRESS_BITS;
    const uint64_t last_page = limit - PAGE;
    const uint64_t value = UINT64_C(0xfedcba9876543210);
    const uint64_t tag = UINT64_C(0x80) << 56;
    map_guest(last_page, PAGE);
    *(uint64_t *)host_of(last_page) = value;
    Outcome out;
    const uint64_t tags[] = {0, UINT64_C(1) << 56, tag, UINT64_C(0xff) << 56};
    for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); ++i) {
        uint64_t addr = last_page | tags[i];
        run(code_at(ew_load), 0, addr, 0, &out);
        CHECK_EQ(out.stopped, STOPPED_SVC);
        CHECK_EQ(out.x[0], value);
        CHECK_EQ(out.x[1], addr);
    }

    run(code_at(ew_store), 0, last_page | tag, 0, &out);
    CHECK_EQ(out.stopped, STOPPED_SVC);
    CHECK_EQ(*(uint64_t *)host_of(last_page + 8), 7);

    const uint64_t outside[] = {limit, limit | tag, last_page | (UINT64_C(1) << 55) | tag};
    for (size_t i = 0; i < sizeof(outside) / sizeof(outside[0]); ++i) {
        run(code_at(ew_load), 0, outside[i], 0, &out);
        CHECK_EQ(out.stopped, STOPPED_FAULT);
        CHECK_EQ(out.signal, SIGSEGV);
        CHECK_EQ(out.address, outside[i]);
    }

    run(code_at(ew_tagged_sp), value, 0, 0, &out);
    uint64_t tagged_sp = (STACK + STACK_BYTES - 64) | tag;
    CHECK_EQ(out.stopped, STOPPED_SVC);
    CHECK_EQ(out.x[10], value);
    CHECK_EQ(out.x[11], 0);
    CHECK_EQ(out.x[12], tagged_sp);
    CHECK_EQ(out.context_sp, tagged_sp);
    CHECK_EQ(out.sp, tagged_sp);
}

int main(void) {
    engine_tier_start();
    if (guest_cpu_host(GUEST_AARCH64, &host_cpu)) unexpected("host CPU");
    if (guest_cpu_model_init(&lse_cpu, GUEST_AARCH64, GUEST_CPU_ARMV8_CRYPTO_LSE, &host_cpu,
                             aarch64_isa_translator.emulated))
        unexpected("CPU model");
    guest_isa_policy_init(&enforce_lse, &lse_cpu, &host_cpu, &aarch64_isa_translator);
    static unsigned char alternate[1 << 16];
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof(alternate)};
    struct sigaction action = {.sa_sigaction = on_host_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    sigemptyset(&action.sa_mask);
    if (sigaltstack(&stack, NULL) || sigaction(SIGSEGV, &action, NULL) || sigaction(SIGBUS, &action, NULL))
        unexpected("signal setup");
    probe_sp_alignment();
    make_cases();

    for (Mode m = NORMAL; m < MODES; ++m) {
        set_up(m);
        unsigned ran = 0, faulted = 0;
        for (size_t i = 0; i < case_count; ++i) {
            if (skipped(&cases[i], m)) continue;
            Outcome *out = &outcomes[m][i];
            run(code_at(cases[i].entry), cases[i].x0, cases[i].x1, cases[i].x2, out);
            if (cases[i].entry == ew_sp) check_sp_case(out, ENGINE_THREADED);
            ++ran;
            if (out->stopped == STOPPED_FAULT) ++faulted;
            if (m != NORMAL) compare(&cases[i], &outcomes[NORMAL][i], out);
        }
        if (m == CHUNKED || m == CHUNKED_40) test_host_only();
        if (m == CHUNKED_40) test_chunk_edge();
        char line[1024];
        aarch64_shadow_format_stats(engine, line, sizeof(line));
        printf("%s: %u programs, %u faulted; %s\n", mode_names[m], ran, faulted, line);
        if (m == NORMAL) {
            // What the cases must give, as the normal run shows them.
            CHECK_EQ(outcomes[NORMAL][2].x[0], 610);                      // fib(15)
            CHECK_EQ(outcomes[NORMAL][2].x[4], STACK + STACK_BYTES);       // SP back where it was
            CHECK_EQ(outcomes[NORMAL][10].x[0], 103);                      // the code as last written
            CHECK_EQ(outcomes[NORMAL][13].x[0], 203);
            CHECK_EQ(outcomes[NORMAL][14].stopped, STOPPED_FAULT);
            CHECK_EQ(outcomes[NORMAL][14].address, HOLE + 8);
            tear_down_normal();
        }
    }
    return check_result();
}
