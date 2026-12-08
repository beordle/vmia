#ifndef VMIA_TESTS_ARCH_AARCH64_ENGINE_HOST_H
#define VMIA_TESTS_ARCH_AARCH64_ENGINE_HOST_H

// The host the engine tests (engine_*.c) run the AArch64 engine on, as a worker would: guest memory
// at the same addresses on the host (a shared mapping of a memfd), a second, always writable view
// of it for replayed stores (AArch64ShadowHost.write_guest), the host's lock with its condition
// variable, guest threads that run until their system call, and the write fault handler a worker
// has. A test defines ENGINE_TEST_NAME, sets memory's regions over the mapping, and starts.

#include "engine/shadow/aarch64.h"
#include "core/linux_errno.h"
#include "core/instance/object.h"
#include "core/task/sys_signal.h"
#include "check.h"

#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static inline uint32_t movz_w0(unsigned value) { return 0x52800000u | (value & 0xffffu) << 5; }
static const uint32_t RET = 0xd65f03c0u;

static unsigned char *code;  // the guest's view (guest address == host address)
static unsigned char *alias; // always writable
static size_t code_bytes;
static GuestMemory memory = {.page_size = FN_PAGE_SIZE};
static const uintptr_t no_bias = 0;
static pthread_mutex_t engine_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t translated = PTHREAD_COND_INITIALIZER;

// What the engine calls of a worker, and of core/, that these guests never reach.
static __attribute__((noreturn)) void unexpected(const char *what) {
    fprintf(stderr, ENGINE_TEST_NAME ": unexpected %s\n", what);
    _exit(2);
}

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
static int trylock(void) { return !pthread_mutex_trylock(&engine_lock); }
static void wait_translated(void) { pthread_cond_wait(&translated, &engine_lock); }
static void wake_translated(void) { pthread_cond_broadcast(&translated); }
static KernelTask *task_of(AArch64ThreadState *state) {
    (void)state;
    return NULL;
}
static void (*stop_on_breakpoint)(uint64_t pc);

static __attribute__((noreturn)) void fatal(uint64_t pc, uint64_t address, int signal, const char *reason) {
    if (signal == SIGTRAP && stop_on_breakpoint) stop_on_breakpoint(pc);
    fprintf(stderr, ENGINE_TEST_NAME ": guest died at %#llx (%#llx), signal %d: %s\n", (unsigned long long)pc,
            (unsigned long long)address, signal, reason);
    _exit(1);
}

static const AArch64ShadowHost host = {
    .memory = &memory, .fixed_bias = &no_bias, .watch = 1,
    .allocate_code = allocate_code, .release_code = release_code, .write_code = write_code,
    .patch_code = patch_code, .protect = protect, .write_guest = write_guest,
    .lock = lock, .unlock = unlock, .trylock = trylock, .wait = wait_translated, .wake = wake_translated,
    .task = task_of, .fatal = fatal,
};

void kernel_lock_acquire(struct KernelTask *task, KernelLockClass cls) { (void)task, (void)cls, unexpected("lock"); }
void kernel_lock_release(struct KernelTask *task) { (void)task, unexpected("unlock"); }
void kernel_signal_deliver(KernelTask *task) { (void)task, unexpected("signal"); }
void kernel_signal_fault(KernelTask *task, int signal, int32_t code_, uint64_t address) {
    (void)task, (void)signal, (void)code_, (void)address, unexpected("fault signal");
}
void kernel_signal_park(KernelTask *task, GuestContext *regs) { (void)task, (void)regs, unexpected("park"); }
// The debugger's all-stop (engine/shadow/gdb_rsp.c): these tests start no debugger session.
int kernel_debug_stop_others(KernelTask *task, GuestContext *regs) {
    (void)task, (void)regs, unexpected("debugger stop");
    return -LINUX_ENOSYS;
}
void kernel_debug_threads(KernelTask *task, void (*each)(void *context, KernelTask *thread, GuestContext *regs),
                          void *context) {
    (void)task, (void)each, (void)context, unexpected("debugger threads");
}
void kernel_debug_resume_others(KernelTask *task) { (void)task, unexpected("debugger resume"); }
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

// What guest memory asks of an instance's objects (core/mm/guest_memory.c, guest_region_image):
// these tests' memory has none.
int kernel_object_key(KernelObjects *view, KernelObjectId id, KernelObjectKey *out) {
    (void)view, (void)id, (void)out;
    return -LINUX_ENOENT;
}

uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *state, uint64_t next_pc) {
    (void)next_pc;
    lock();
    aarch64_shadow_leave_locked(state);
    unlock();
    longjmp(current->back, 1);
}

// The engine of `memory` (engine_host_start).
static AArch64ShadowSpace *engine;

// Enter the engine with the caller's complete architectural register state.
static void run_configured(GuestThread *thread, uint64_t entry) {
    current = thread;
    AArch64ThreadState *state = &thread->state;
    state->dispatch_sp = thread->dispatch_stack + sizeof(thread->dispatch_stack);
    aarch64_shadow_thread_attach(engine, state);
    if (!setjmp(thread->back)) {
        lock();
        uintptr_t shadow = aarch64_shadow_enter_locked(engine, state, entry);
        unlock();
        if (!shadow) unexpected("entry");
        aarch64_shadow_enter_asm(state, shadow);
    }
}

// Runs guest code at `entry` with x1..x5 as given; returns its x0.
static inline uint64_t run(GuestThread *thread, uint64_t entry, uint64_t x1, uint64_t x2, uint64_t x3, uint64_t x5) {
    AArch64ThreadState *state = &thread->state;
    state->saved_x[1] = x1, state->saved_x[2] = x2, state->saved_x[3] = x3, state->saved_x[5] = x5;
    state->saved_sp = (uintptr_t)(thread->guest_stack + sizeof(thread->guest_stack));
    run_configured(thread, entry);
    return state->saved_x[0];
}

// A write to a watched page, as a worker takes it.
static void on_fault(int signal, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    uint64_t address = (uintptr_t)info->si_addr;
    if (address - (uintptr_t)code >= code_bytes) {
        fprintf(stderr, ENGINE_TEST_NAME ": fault at %#llx\n", (unsigned long long)address);
        _exit(3);
    }
    AArch64WriteFault fault = {.insn = *(const uint32_t *)(uintptr_t)uc->uc_mcontext.pc, .host_address = address};
    for (int i = 0; i < 31; ++i) fault.regs.x[i] = uc->uc_mcontext.regs[i];
    fault.regs.sp = uc->uc_mcontext.sp;
    lock();
    int result = aarch64_shadow_write_fault(engine, address, &fault);
    unlock();
    if (result == AARCH64_WRITE_REPLAYED) {
        uc->uc_mcontext.pc += 4;
        if (fault.writeback >= 0) uc->uc_mcontext.regs[fault.writeback] = fault.writeback_value;
    } else if (result != AARCH64_WRITE_RETRY) {
        fprintf(stderr, ENGINE_TEST_NAME ": the guest's own fault at %#llx\n", (unsigned long long)address);
        _exit(3);
    }
    (void)signal;
}

// Maps `bytes` of guest memory, both views, zeroed: the test then writes its code and sets the
// regions over it (engine_host_start).
static void engine_host_map(size_t bytes) {
    int fd = memfd_create(ENGINE_TEST_NAME, 0);
    if (fd < 0 || ftruncate(fd, (off_t)bytes)) unexpected("memfd");
    code = mmap(NULL, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_SHARED, fd, 0);
    alias = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (code == MAP_FAILED || alias == MAP_FAILED) unexpected("mapping");
    code_bytes = bytes;
}

// The guest's code is written and its regions set: the engine starts, and write faults go to it.
static void engine_host_start(const GuestRegion *regions, size_t count) {
    __builtin___clear_cache((char *)code, (char *)code + code_bytes);
    memory.regions = (GuestRegion *)regions;
    memory.region_count = count;
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_NODEFER};
    sigaction(SIGSEGV, &action, NULL);
    if (!(engine = aarch64_shadow_init(&host))) unexpected("engine");
}

// A field of the engine's statistics line (aarch64_shadow_format_stats), `name` with its " " and "=".
static inline uint64_t engine_stat(const char *line, const char *name) {
    const char *at = strstr(line, name);
    return at ? strtoull(at + strlen(name), NULL, 10) : 0;
}

#endif
