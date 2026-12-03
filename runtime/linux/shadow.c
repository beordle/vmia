// The shadow and AOT engines on a Linux x86-64 host (linux/engine.h): the host side of
// engine/shadow/x86_64.h. They differ only in that the AOT engine translates the program before
// it starts (x86_shadow_translate_image), with translated images kept in the content cache
// (host/posix/content_cache.h, kind "x86-64-image").
//
// Translated code reaches the thread's X86ThreadState through the GS base, which points to the
// thread's LinuxGuestThread (its `self` and `engine_state` fields). The FS base stays the host's:
// translated code reads the guest's from the thread state. So C code here needs no segment
// switching.
//
// Write watches on writable guest code fault with SIGSEGV; any other fault is the guest's, and
// ends the process with that signal, as Linux does when the guest has no handler.

#include "engine.h"
#include "../abi/x86_64/context.h"
#include "../arch/x86_64/shadow_abi.h"
#include "../core/errno_map.h"
#include "../engine/shadow/x86_64.h"
#include "../host/posix/content_cache.h"

#include <asm/prctl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <unistd.h>

_Static_assert(offsetof(LinuxGuestThread, engine_state) == X86_THREAD_BLOCK_STATE, "thread block: state");
_Static_assert(offsetof(LinuxGuestThread, self) == X86_THREAD_BLOCK_SELF, "thread block: self");

enum {
    PAGE_BYTES = 4096,
    EXIT_WORKER_FAILURE = 125,
};

static struct {
    LinuxSyscallHandler handler;
    LinuxAddressSpace *space;
    // ELFRUN_SHADOW_STATS: the engine's statistics go to stderr when the guest calls exit_group.
    int print_stats;
} engine;

static const char cache_kind[] = "x86-64-image";

// Each guest thread's translator state and the top of the host stack its engine code runs on. The
// state is first: the thread block's engine_state points to both.
typedef struct {
    _Alignas(16) X86ThreadState state;
    void *dispatch_top;
} ShadowThread;

// Code banks are reserved without access and without commit charge (MAP_NORESERVE); commit_code
// makes the parts the engine uses read-write-execute, and only those count against the commit
// limit.
static void *allocate_code(uintptr_t address, size_t size) {
    // Code banks never go inside the guest's address range: the guest could map over them.
    if (address && address + size > engine.space->low && address < engine.space->high) return NULL;
    void *code = mmap((void *)address, size, PROT_NONE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | (address ? MAP_FIXED_NOREPLACE : 0), -1, 0);
    if (code == MAP_FAILED) return NULL;
    if (address && (uintptr_t)code != address) { // a kernel without MAP_FIXED_NOREPLACE
        munmap(code, size);
        return NULL;
    }
    return code;
}

static int commit_code(void *address, size_t size) {
    return mprotect(address, size, PROT_READ | PROT_WRITE | PROT_EXEC) ? -1 : 0;
}

static void protect_page(uint64_t page, int writable) {
    // The page keeps its guest permissions apart from write; watched pages are executable code.
    mprotect((void *)(uintptr_t)page, PAGE_BYTES, PROT_READ | PROT_EXEC | (writable ? PROT_WRITE : 0));
}

static _Noreturn void fault(uint64_t guest_rip, X86ShadowFault kind) {
    (void)guest_rip;
    if (kind == X86_SHADOW_FAULT_INTERNAL) _exit(EXIT_WORKER_FAILURE);
    // There is no guest handler to run: the process ends with the signal, as on Linux.
    int signal_number = kind == X86_SHADOW_FAULT_ILLEGAL ? SIGILL : SIGSEGV;
    signal(signal_number, SIG_DFL);
    raise(signal_number);
    _exit(128 + signal_number);
}

// The counter emulated RDTSC reads: monotonic nanoseconds.
static uint64_t read_tsc(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}

static int random_bytes(void *buffer, size_t size) {
    return getrandom(buffer, size, 0) == (ssize_t)size ? 0 : -1;
}

// A loaded cache entry: its descriptor, and a shared read-only view of all of it.
typedef struct {
    int fd;
    void *view;
    size_t size;
} CacheEntry;

static int cache_load(const unsigned char key[32], const void **data, size_t *size, void **handle) {
    CacheEntry entry = {.fd = posix_content_cache_open(cache_kind, key, &entry.size)};
    if (entry.fd < 0) return -1;
    CacheEntry *copy = malloc(sizeof(*copy));
    entry.view = mmap(NULL, entry.size, PROT_READ, MAP_SHARED, entry.fd, 0);
    if (!copy || entry.view == MAP_FAILED) {
        if (entry.view != MAP_FAILED) munmap(entry.view, entry.size);
        close(entry.fd);
        free(copy);
        return -1;
    }
    *copy = entry;
    *data = entry.view;
    *size = entry.size;
    *handle = copy;
    return 0;
}

static void cache_release(void *handle) {
    CacheEntry *entry = handle;
    munmap(entry->view, entry->size);
    close(entry->fd);
    free(entry);
}

// A private mapping of the file: its pages stay the page cache's, shared with every process
// mapping the entry, until something writes one.
static int cache_map(void *handle, uint64_t offset, void *address, size_t size) {
    const CacheEntry *entry = handle;
    void *mapped = mmap(address, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, entry->fd,
                        (off_t)offset);
    return mapped == address ? 0 : -1;
}

static void cache_store(const unsigned char key[32], const void *data, size_t size) {
    posix_content_cache_store(cache_kind, key, data, size);
}

static void lock_memory(void) { linux_memory_read_lock(engine.space); }
static void unlock_memory(void) { linux_memory_read_unlock(engine.space); }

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
    engine.space = config->space;
    engine.print_stats = getenv("ELFRUN_SHADOW_STATS") != NULL;
    const X86ShadowHost host = {
        .memory = &config->space->memory,
        .lock_memory = lock_memory,
        .unlock_memory = unlock_memory,
        .allocate_code = allocate_code,
        .commit_code = commit_code,
        .protect_page = protect_page,
        .fault = fault,
        .policy = config->insn_policy,
        .insn = {.read_tsc = read_tsc, .random = random_bytes},
        .cache_load = cache_load,
        .cache_release = cache_release,
        .cache_store = cache_store,
        .cache_map = cache_map,
        .trace = getenv("ELFRUN_SHADOW_TRACE") != NULL,
    };
    if (x86_shadow_init(&host)) return "cannot start the shadow engine";
    // The worker forks (guest fork): the child must not inherit the engine's lock held.
    if (pthread_atfork(x86_shadow_lock, x86_shadow_unlock, x86_shadow_unlock))
        return "cannot register the engine's fork handlers";
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    const int caught[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (size_t i = 0; i < sizeof(caught) / sizeof(caught[0]); ++i)
        if (sigaction(caught[i], &action, NULL)) return "cannot install the engine's signal handlers";
    return NULL;
}

static ShadowThread *shadow_of(LinuxGuestThread *thread) { return (ShadowThread *)thread->engine_state; }

static ShadowThread *new_shadow_thread(void) {
    ShadowThread *shadow = aligned_alloc(16, sizeof(*shadow));
    if (shadow) memset(shadow, 0, sizeof(*shadow));
    return shadow;
}

static int shadow_attach(LinuxGuestThread *thread, void *dispatch_top) {
    ShadowThread *shadow = shadow_of(thread);
    int created = !shadow;
    if (created && !(shadow = new_shadow_thread())) return -LINUX_ENOMEM;
    int error = linux_thread_prepare(thread);
    if (!error && syscall(SYS_arch_prctl, ARCH_SET_GS, (unsigned long)(uintptr_t)thread)) {
        linux_thread_release(thread);
        error = -LINUX_EPERM;
    }
    if (error) {
        if (created) free(shadow);
        return error;
    }
    shadow->dispatch_top = dispatch_top;
    shadow->state.dispatch_sp = dispatch_top;
    thread->engine_state = &shadow->state;
    return 0;
}

static _Noreturn void shadow_enter(LinuxGuestThread *thread, const LinuxProgram *program) {
    ShadowThread *shadow = shadow_of(thread);
    x86_shadow_thread_init(&shadow->state, shadow->dispatch_top, program->entry, program->sp);
    shadow->state.fs_base = thread->guest_fs;
    x86_64_shadow_enter_asm(&shadow->state, x86_shadow_lookup_or_translate(program->entry));
}

static _Noreturn void aot_enter(LinuxGuestThread *thread, const LinuxProgram *program) {
    for (size_t i = 0; i < program->image_count; ++i) x86_shadow_translate_image(&program->images[i]);
    shadow_enter(thread, program);
}

static int shadow_clone(LinuxGuestThread *parent, LinuxGuestThread *child, uint64_t stack) {
    ShadowThread *shadow = new_shadow_thread();
    if (!shadow) return -LINUX_ENOMEM;
    x86_shadow_thread_clone(&shadow->state, &shadow_of(parent)->state, NULL, stack);
    shadow->state.fs_base = child->guest_fs;
    child->engine_state = &shadow->state;
    return 0;
}

static _Noreturn void shadow_resume(LinuxGuestThread *thread) {
    X86ThreadState *state = &shadow_of(thread)->state;
    x86_64_shadow_enter_asm(state, x86_shadow_lookup_or_translate(state->saved_rip));
}

static void shadow_detach(LinuxGuestThread *thread) {
    linux_thread_release(thread);
    free(shadow_of(thread));
    thread->engine_state = NULL;
}

// Called by the syscall trampoline of translated code (arch/x86_64/shadow_entry.S), on the
// thread's dispatch stack.
uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip) {
    LinuxGuestThread *thread = linux_thread_current();
    state->saved_rip = next_rip;
    GuestContext regs;
    x86_shadow_save_context(&regs, state);
    GuestSyscall call = {
        .number = state->saved_rax,
        .args = {state->saved_rdi, state->saved_rsi, state->saved_rdx,
                 state->saved_r10, state->saved_r8, state->saved_r9},
        .regs = &regs,
    };
    thread->guest_fs = state->fs_base;
    if (engine.print_stats && call.number == SYS_exit_group) x86_shadow_print_stats();
    engine.handler(thread, &call);
    x86_shadow_load_context(state, &regs);
    state->fs_base = thread->guest_fs; // arch_prctl(ARCH_SET_FS)
    return x86_shadow_lookup_or_translate(state->saved_rip);
}

const LinuxEngine linux_shadow_engine = {
    .name = "shadow",
    .init = shadow_init,
    .attach = shadow_attach,
    .enter = shadow_enter,
    .clone = shadow_clone,
    .resume = shadow_resume,
    .detach = shadow_detach,
};

const LinuxEngine linux_aot_engine = {
    .name = "aot",
    .init = shadow_init,
    .attach = shadow_attach,
    .enter = aot_enter,
    .clone = shadow_clone,
    .resume = shadow_resume,
    .detach = shadow_detach,
};
