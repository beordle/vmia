// The shadow engine on a Linux x86-64 host (linux/engine.h): the host side of
// engine/shadow/x86_64.h.
//
// Translated code reaches the thread's X86ThreadState through the GS base, which points to the
// thread's LinuxGuestThread (its `self` and `engine_state` fields). The FS base stays the host's:
// translated code reads the guest's from the thread state. So C code here needs no segment
// switching, and the engine needs neither FSGSBASE nor Syscall User Dispatch.
//
// Write watches on writable guest code fault with SIGSEGV; any other fault is the guest's, and
// ends the process with that signal, as Linux does when the guest has no handler.

#include "engine.h"
#include "../arch/x86_64/shadow_abi.h"
#include "../core/errno_map.h"
#include "../engine/shadow/x86_64.h"

#include <asm/prctl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

_Static_assert(offsetof(LinuxGuestThread, engine_state) == X86_THREAD_BLOCK_STATE, "thread block: state");
_Static_assert(offsetof(LinuxGuestThread, self) == X86_THREAD_BLOCK_SELF, "thread block: self");

enum {
    PAGE_BYTES = 4096,
    DISPATCH_STACK_BYTES = 1 << 20, // the host stack the engine and the kernel layer run on
    EXIT_WORKER_FAILURE = 125,
};

static struct {
    LinuxSyscallHandler handler;
    uint64_t guest_low, guest_high;
} engine;

// Each guest thread's translator state and the host stack its engine code runs on. The state is
// first: the thread block's engine_state points to both.
typedef struct {
    _Alignas(16) X86ThreadState state;
    unsigned char *dispatch_stack;
} ShadowThread;

static void *allocate_code(uintptr_t address, size_t size) {
    // Code banks never go inside the guest's address range: the guest could map over them.
    if (address && address + size > engine.guest_low && address < engine.guest_high) return NULL;
    void *code = mmap((void *)address, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS | (address ? MAP_FIXED_NOREPLACE : 0), -1, 0);
    if (code == MAP_FAILED) return NULL;
    if (address && (uintptr_t)code != address) { // a kernel without MAP_FIXED_NOREPLACE
        munmap(code, size);
        return NULL;
    }
    return code;
}

static void protect_page(uint64_t page, int writable) {
    // The page keeps its guest permissions apart from write; watched pages are executable code.
    mprotect((void *)(uintptr_t)page, PAGE_BYTES, PROT_READ | PROT_EXEC | (writable ? PROT_WRITE : 0));
}

static _Noreturn void fault(uint64_t guest_rip, int translation_failed) {
    (void)guest_rip;
    if (translation_failed) _exit(EXIT_WORKER_FAILURE);
    // Executing memory that is not executable: SIGSEGV, with no guest handler to run.
    signal(SIGSEGV, SIG_DFL);
    raise(SIGSEGV);
    _exit(128 + SIGSEGV);
}

static void on_fault(int signal, siginfo_t *info, void *context) {
    (void)context;
    if (signal == SIGSEGV && info->si_code == SEGV_ACCERR && x86_shadow_write_fault((uintptr_t)info->si_addr))
        return; // a write watch: the write is retried on a writable page
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    sigaction(signal, &action, NULL);
}

static const char *shadow_init(const LinuxEngineConfig *config) {
    engine.handler = config->handler;
    engine.guest_low = config->guest_low;
    engine.guest_high = config->guest_high;
    const X86ShadowHost host = {
        .memory = config->memory,
        .allocate_code = allocate_code,
        .protect_page = protect_page,
        .fault = fault,
        .trace = getenv("ELFRUN_SHADOW_TRACE") != NULL,
    };
    if (x86_shadow_init(&host)) return "cannot start the shadow engine";
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    const int caught[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (size_t i = 0; i < sizeof(caught) / sizeof(caught[0]); ++i)
        if (sigaction(caught[i], &action, NULL)) return "cannot install the engine's signal handlers";
    return NULL;
}

static uint64_t fs_base(void) {
    uint64_t value = 0;
    syscall(SYS_arch_prctl, ARCH_GET_FS, &value);
    return value;
}

static int shadow_attach(LinuxGuestThread *thread) {
    ShadowThread *shadow = aligned_alloc(16, sizeof(*shadow));
    if (!shadow) return -LINUX_ENOMEM;
    shadow->dispatch_stack = malloc(DISPATCH_STACK_BYTES);
    int error = shadow->dispatch_stack ? linux_thread_prepare(thread, fs_base()) : -LINUX_ENOMEM;
    if (!error && syscall(SYS_arch_prctl, ARCH_SET_GS, (unsigned long)(uintptr_t)thread)) error = -LINUX_EPERM;
    if (error) {
        free(shadow->dispatch_stack);
        free(shadow);
        return error;
    }
    thread->engine_state = &shadow->state;
    return 0;
}

static ShadowThread *shadow_of(LinuxGuestThread *thread) { return (ShadowThread *)thread->engine_state; }

static _Noreturn void shadow_enter(LinuxGuestThread *thread, uint64_t entry, uint64_t sp) {
    ShadowThread *shadow = shadow_of(thread);
    uintptr_t top = ((uintptr_t)shadow->dispatch_stack + DISPATCH_STACK_BYTES) & ~(uintptr_t)15;
    x86_shadow_thread_init(&shadow->state, (void *)top, entry, sp);
    shadow->state.fs_base = thread->guest_fs;
    x86_64_shadow_enter_asm(&shadow->state, x86_shadow_lookup_or_translate(entry));
}

// Called by the syscall trampoline of translated code (arch/x86_64/shadow_entry.S), on the
// thread's dispatch stack.
uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip) {
    LinuxGuestThread *thread = linux_thread_current();
    state->saved_rip = next_rip;
    GuestSyscall call = {
        .number = state->saved_rax,
        .args = {state->saved_rdi, state->saved_rsi, state->saved_rdx,
                 state->saved_r10, state->saved_r8, state->saved_r9},
    };
    thread->guest_fs = state->fs_base;
    state->saved_rax = (uint64_t)engine.handler(thread, &call);
    state->fs_base = thread->guest_fs; // arch_prctl(ARCH_SET_FS)
    return x86_shadow_lookup_or_translate(state->saved_rip);
}

const LinuxEngine linux_shadow_engine = {
    .name = "shadow",
    .init = shadow_init,
    .attach = shadow_attach,
    .enter = shadow_enter,
};
