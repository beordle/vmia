// The Linux AArch64 shadow engine (host/linux/engine.h): runs AArch64 Linux guest processes on an
// AArch64 Linux host through engine/shadow/aarch64.h.

#include "engine.h"
#include "snapshot_lazy.h"
#include "syscall_filter.h"

#include "abi/aarch64/context.h"
#include "arch/aarch64/insn_isa.h"
#include "core/event/kernel_lock.h"
#include "core/host_sync.h"
#include "core/task/clock.h"
#include "core/linux_errno.h"
#include "core/task/exec_hooks.h"
#include "core/task/task.h"
#include "core/task/task.h"
#include "engine/shadow/aarch64.h"
#include "engine/shadow/gdb_rsp.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

struct LinuxEngineSpace {
    AArch64ShadowSpace *shadow;
    LinuxAddressSpace *address_space;
    AArch64ShadowHost host;
    int closed;
    struct LinuxEngineSpace *next;
};

typedef struct {
    AArch64ThreadState arch; // first: AArch64ThreadState * == ShadowThread *
    LinuxGuestThread *owner;
    LinuxEngineSpace *space;
    uint64_t start_pc;
    void *dispatch_top;
    LinuxLazyRetry lazy_retry;
} ShadowThread;

static struct {
    LinuxSyscallHandler handler;
    LinuxSafePoint safe_point;
    void (*sent_signal)(int signal, siginfo_t *info, void *context);
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    uintptr_t fixed_bias;
    int redirect_low_window;
    pthread_mutex_t lock;
    pthread_mutex_t wait_lock;
    pthread_cond_t translated;
    uint64_t wakes;
    LinuxEngineSpace *spaces;
    int darwin_syscalls;
    int gdb_first_stop;
    int initialized;
} engine = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .wait_lock = PTHREAD_MUTEX_INITIALIZER,
    .translated = PTHREAD_COND_INITIALIZER,
};

static _Thread_local KernelRwLock *held_mm;

static ShadowThread *shadow_of(LinuxGuestThread *thread) {
    return (ShadowThread *)thread->engine_state;
}

static LinuxEngineSpace *current_space(void) {
    LinuxGuestThread *cur = linux_thread_current();
    if (cur && cur->engine_state) return ((ShadowThread *)cur->engine_state)->space;
    return __atomic_load_n(&engine.spaces, __ATOMIC_ACQUIRE);
}

static KernelRwLock *engine_mm(void) {
    const KernelTask *task = kernel_current;
    if (task && (task->locks_held & KERNEL_HELD_MEMORY)) return NULL;
    LinuxEngineSpace *space = current_space();
    return space && space->address_space ? space->address_space->lock : NULL;
}

static void lock_engine(void) {
    KernelRwLock *mm = engine_mm();
    if (mm) {
        kernel_rwlock_read_lock(mm);
        kernel_mm_external_held(1);
    }
    pthread_mutex_lock(&engine.lock);
    held_mm = mm;
}

static void unlock_engine(void) {
    KernelRwLock *mm = held_mm;
    held_mm = NULL;
    pthread_mutex_unlock(&engine.lock);
    if (mm) {
        kernel_mm_external_held(-1);
        kernel_rwlock_read_unlock(mm);
    }
}

static int trylock_engine(void) {
    KernelRwLock *mm = engine_mm();
    if (mm && !kernel_rwlock_try_read_lock(mm)) return 0;
    if (pthread_mutex_trylock(&engine.lock) != 0) {
        if (mm) kernel_rwlock_read_unlock(mm);
        return 0;
    }
    if (mm) kernel_mm_external_held(1);
    held_mm = mm;
    return 1;
}

static void wait_engine(void) {
    pthread_mutex_lock(&engine.wait_lock);
    uint64_t seen = engine.wakes;
    unlock_engine();
    while (engine.wakes == seen) pthread_cond_wait(&engine.translated, &engine.wait_lock);
    pthread_mutex_unlock(&engine.wait_lock);
    lock_engine();
}

static void wake_engine(void) {
    pthread_mutex_lock(&engine.wait_lock);
    ++engine.wakes;
    pthread_cond_broadcast(&engine.translated);
    pthread_mutex_unlock(&engine.wait_lock);
}

static void lock_engine_state(void) { pthread_mutex_lock(&engine.lock); }
static void unlock_engine_state(void) { pthread_mutex_unlock(&engine.lock); }

// ---- Host primitives for AArch64ShadowHost ------------------------------------------------------

static void *allocate_code(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

static void release_code(void *address, size_t size) {
    if (address) munmap(address, size);
}

static void write_code(void *destination, const void *source, size_t size) {
    memcpy(destination, source, size);
    __builtin___clear_cache((char *)destination, (char *)destination + size);
}

static void patch_code(uint32_t *site, uint32_t instruction) {
    __atomic_store_n(site, instruction, __ATOMIC_RELEASE);
    __builtin___clear_cache((char *)site, (char *)site + sizeof(uint32_t));
}

static int protect(uint64_t guest_address, size_t size, int writable) {
    LinuxEngineSpace *space = current_space();
    if (!space || !space->address_space) return -1;
    void *host_addr = guest_memory_data(&space->address_space->memory, guest_address);
    return mprotect(host_addr, size, writable ? (PROT_READ | PROT_WRITE) : PROT_READ) == 0 ? 0 : -1;
}

static KernelTask *task_of_state(AArch64ThreadState *state) {
    return ((ShadowThread *)state)->owner->task;
}

static void fatal_signal(uint64_t guest_pc, uint64_t address, int signal, const char *reason) __attribute__((noreturn));
static void fatal_signal(uint64_t guest_pc, uint64_t address, int signal, const char *reason) {
    fprintf(stderr, "vmia: stopped at %#llx (address %#llx): %s\n",
            (unsigned long long)guest_pc, (unsigned long long)address, reason ? reason : "fatal");
    _exit(128 + (signal & 0x7f));
}

static void safe_point_cb(AArch64ThreadState *state, GuestContext *regs, const KernelGuestFault *fault) {
    ShadowThread *st = (ShadowThread *)state;
    LinuxGuestThread *owner = st->owner;
    atomic_store(&owner->interrupted, 0);
    KernelGuestFault raised;
    fault = aarch64_shadow_classify_window_fault(&st->space->address_space->memory, owner->task, fault, &raised);
    engine.safe_point(owner, regs, fault);
}

// ---- Fault & async signal handlers --------------------------------------------------------------

static uint64_t fault_syndrome(const ucontext_t *uc) {
    const unsigned char *records = (const unsigned char *)uc->uc_mcontext.__reserved;
    size_t size = sizeof(uc->uc_mcontext.__reserved);
    enum { LINUX_ESR_MAGIC = 0x45535201, LINUX_ESR_SIZE = 16 };
    struct { uint32_t magic, size; } header;
    for (size_t at = 0; at + sizeof(header) <= size;) {
        memcpy(&header, records + at, sizeof(header));
        if (header.size < sizeof(header) || header.size > size - at) break;
        if (header.magic == LINUX_ESR_MAGIC && header.size == LINUX_ESR_SIZE) {
            uint64_t esr;
            memcpy(&esr, records + at + sizeof(header), sizeof(esr));
            return esr;
        }
        at += header.size;
    }
    return 0;
}

static void on_fault(int signal, siginfo_t *info, void *context) {
    LinuxGuestThread *cur = linux_thread_current();
    ShadowThread *st = cur ? shadow_of(cur) : NULL;
    LinuxEngineSpace *space = st ? st->space : __atomic_load_n(&engine.spaces, __ATOMIC_ACQUIRE);

    if (signal == SIGSEGV && space && space->address_space) {
        uintptr_t raw = (uintptr_t)info->si_addr;
        if (guest_window_table_fault(&space->address_space->window, raw)) return;
        if (info->si_code == SEGV_ACCERR) {
            const GuestWindow *window = space->address_space->memory.window;
            uint64_t gaddr = window ? (guest_window_holds(window, raw) ? guest_window_guest(window, raw) : raw) : raw;
            SnapshotLazy *lazy = space->address_space->memory.lazy;
            if (lazy && linux_snapshot_lazy_fault(lazy->host, gaddr, st ? &st->lazy_retry : NULL) == 1)
                return;
            lock_engine();
            int watched = aarch64_shadow_write_fault(space->shadow, gaddr, NULL);
            unlock_engine();
            if (watched) return;
        }
    }

    if (info->si_code <= 0 && engine.sent_signal) {
        engine.sent_signal(signal, info, context);
        return;
    }

    if (space && context) {
        ucontext_t *uc = (ucontext_t *)context;
        uint64_t guest_pc = 0;
        if (aarch64_shadow_find(space->shadow, (uintptr_t)uc->uc_mcontext.pc, &guest_pc)) {
            if (debug_option("shadow-faults")) {
                uint32_t insn = 0;
                memcpy(&insn, (const void *)(uintptr_t)guest_pc, sizeof(insn));
                fprintf(stderr, "[shadow-fault] sig=%d code=%d si_addr=%p guest_pc=0x%llx insn=0x%08x\n",
                        signal, info->si_code, info->si_addr, (unsigned long long)guest_pc, insn);
            }
            AArch64ThreadState *state = (AArch64ThreadState *)(uintptr_t)uc->uc_mcontext.regs[28];
            aarch64_shadow_defer_fault(state, signal, info->si_code, (uintptr_t)info->si_addr);
            if (signal == SIGBUS && info->si_code == BUS_ADRALN && fault_syndrome(uc) == FN_ESR_SP_ALIGNMENT)
                state->fault_esr = FN_ESR_SP_ALIGNMENT;
            state->trap_arg = guest_pc;
            uc->uc_mcontext.pc = (unsigned long long)(uintptr_t)aarch64_shadow_async_signal_trampoline;
            return;
        }
    }

    // Unhandled host fault: restore default and re-raise.
    if (debug_option("shadow-faults") && context) {
        ucontext_t *uc = (ucontext_t *)context;
        uint64_t fpc = (uint64_t)uc->uc_mcontext.pc;
        fprintf(stderr, "[host-fault] sig=%d code=%d si_addr=%p pc=0x%llx lr=0x%llx\n",
                signal, info ? info->si_code : 0, info ? info->si_addr : NULL,
                (unsigned long long)fpc, (unsigned long long)uc->uc_mcontext.regs[30]);
        FILE *mf = fopen("/proc/self/maps", "r");
        if (mf) {
            char line[512];
            while (fgets(line, sizeof(line), mf)) {
                unsigned long long lo = 0, hi = 0, off = 0;
                if (sscanf(line, "%llx-%llx %*4s %llx", &lo, &hi, &off) == 3 && fpc >= lo && fpc < hi) {
                    fprintf(stderr, "[host-fault] map off=0x%llx line=%s",
                            (unsigned long long)(fpc - lo + off), line);
                    break;
                }
            }
            fclose(mf);
        }
    }
    struct sigaction def = {.sa_handler = SIG_DFL};
    sigemptyset(&def.sa_mask);
    sigaction(signal, &def, NULL);
    linux_signal_self(signal); // not raise(): tkill is on neither filter (syscall_filter.h)
}

// ---- Syscall entry from translated AArch64 code -------------------------------------------------

uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *arch_state, uint64_t next_pc) {
    ShadowThread *st = (ShadowThread *)arch_state;
    int is_darwin = st->owner->task && st->owner->task->process && st->owner->task->process->darwin.active;
    uint64_t nr = is_darwin ? arch_state->saved_x[16] : arch_state->saved_x[8];
    int parked_fast = 0;
    if (!is_darwin && nr != 220 && nr != 435 && nr != 221 && nr != 139 && nr != 93 && nr != 94 && !gdb_rsp_active())
        parked_fast = aarch64_shadow_park_fast(st->space->shadow, arch_state);
    if (!parked_fast) {
        lock_engine();
        aarch64_shadow_leave_locked(arch_state);
        unlock_engine();
    }

    GuestContext regs;
    aarch64_shadow_save_context(&regs, arch_state, next_pc);
    st->start_pc = next_pc;
    // Entering the kernel answers any pending kick so host calls inside this syscall do not
    // spin on -EINTR; after the syscall returns, if a kick arrived in the meantime, run a
    // safe point so pending signals / freeze requests are delivered promptly.
    atomic_store(&st->owner->interrupted, 0);
    GuestSyscall call = {
        .number = is_darwin ? regs.x[16] : regs.x[8],
        .args = {regs.x[0], regs.x[1], regs.x[2], regs.x[3], regs.x[4], regs.x[5]},
        .regs = &regs,
    };
    engine.handler(st->owner, &call);
    if (atomic_exchange(&st->owner->interrupted, 0)) {
        if (parked_fast) {
            lock_engine();
            aarch64_shadow_leave_locked(arch_state);
            unlock_engine();
            parked_fast = 0;
        }
        engine.safe_point(st->owner, &regs, NULL);
    }
    uint64_t pc = aarch64_shadow_load_context(arch_state, &regs);

    uintptr_t shadow;
    if (parked_fast) {
        shadow = aarch64_shadow_unpark_fast(st->space->shadow, arch_state, pc);
        if (shadow) return shadow;
        lock_engine();
        aarch64_shadow_leave_locked(arch_state);
        shadow = aarch64_shadow_enter_locked(st->space->shadow, arch_state, pc);
        unlock_engine();
    } else {
        lock_engine();
        shadow = aarch64_shadow_enter_locked(st->space->shadow, arch_state, pc);
        unlock_engine();
    }
    if (!shadow) fatal_signal(pc, pc, SIGSEGV, "invalid continuation PC");
    return shadow;
}

// ---- Fork handling ------------------------------------------------------------------------------

static void before_fork(void) {
    pthread_mutex_lock(&engine.lock);
    pthread_mutex_lock(&engine.wait_lock);
}

static void after_fork_parent(void) {
    pthread_mutex_unlock(&engine.wait_lock);
    pthread_mutex_unlock(&engine.lock);
}

static void after_fork_child(void) {
    pthread_mutex_init(&engine.lock, NULL);
    pthread_mutex_init(&engine.wait_lock, NULL);
    pthread_cond_init(&engine.translated, NULL);
    engine.wakes = 0;
    engine.gdb_first_stop = 0;
    held_mm = NULL;
    for (LinuxEngineSpace *s = engine.spaces; s; s = s->next) {
        if (!s->closed && s->shadow) aarch64_shadow_forked(s->shadow, 1);
    }
}

// ---- LinuxEngine implementation -----------------------------------------------------------------

static const char *shadow_init(const LinuxEngineConfig *config) {
    engine.handler = config->handler;
    engine.safe_point = config->safe_point;
    engine.sent_signal = config->sent_signal;
    engine.cpu = config->cpu;
    engine.isa = config->isa;
    if (!engine.initialized) {
        pthread_atfork(before_fork, after_fork_parent, after_fork_child);
        struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
        sigemptyset(&action.sa_mask);
        sigaddset(&action.sa_mask, LINUX_KICK_SIGNAL);
        const int faults[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
        for (size_t i = 0; i < sizeof(faults) / sizeof(faults[0]); ++i) {
            if (sigaction(faults[i], &action, NULL)) return "cannot install fault signal handler";
        }
        engine.initialized = 1;
    }
    return NULL;
}

static const char *shadow_open(LinuxAddressSpace *space, LinuxEngineSpace **out) {
    LinuxEngineSpace *found = NULL;
    lock_engine_state();
    for (LinuxEngineSpace *s = engine.spaces; s; s = s->next) {
        if (s->closed) {
            found = s;
            found->closed = 0;
            break;
        }
    }
    unlock_engine_state();

    AArch64ShadowHost host = {
        .monotonic_ns = host_clock_monotonic_ns, // the engine's pace: the host's clock
        .memory = &space->memory,
        .window = space->memory.window,
        .fixed_bias = &engine.fixed_bias,
        .redirect_low_window = &engine.redirect_low_window,
        .darwin_syscalls = &engine.darwin_syscalls,
        .cpu = &engine.cpu,
        .isa = &engine.isa,
        .watch = 1,
        .restore_on_invalidate = 1,
        .allocate_code = allocate_code,
        .release_code = release_code,
        .write_code = write_code,
        .patch_code = patch_code,
        .protect = protect,
        .lock = lock_engine,
        .unlock = unlock_engine,
        .trylock = trylock_engine,
        .wait = wait_engine,
        .wake = wake_engine,
        .task = task_of_state,
        .fatal = fatal_signal,
        .safe_point = safe_point_cb,
    };

    if (found) {
        found->address_space = space;
        found->host = host;
        lock_engine_state();
        aarch64_shadow_rebind(found->shadow, &found->host);
        unlock_engine_state();
        exec_hooks_set(&space->memory, &aarch64_shadow_exec_hooks, found->shadow);
        *out = found;
        return NULL;
    }

    LinuxEngineSpace *own = calloc(1, sizeof(*own));
    if (!own) return "out of memory";
    own->address_space = space;
    own->host = host;
    own->shadow = aarch64_shadow_init(&own->host);
    if (!own->shadow) {
        free(own);
        return "cannot initialize AArch64 shadow engine";
    }
    exec_hooks_set(&space->memory, &aarch64_shadow_exec_hooks, own->shadow);

    int first = (__atomic_load_n(&engine.spaces, __ATOMIC_ACQUIRE) == NULL);
    lock_engine_state();
    own->next = engine.spaces;
    __atomic_store_n(&engine.spaces, own, __ATOMIC_RELEASE);
    unlock_engine_state();

    if (first) {
        int gdb_port = gdb_rsp_port();
        if (gdb_port < 0) return "--debug gdb=PORT: not a port";
        if (gdb_port > 0) {
            if (aarch64_shadow_gdb_init(own->shadow, gdb_port, STDERR_FILENO) != 0)
                return "cannot start the GDB/LLDB server (--debug gdb)";
            engine.gdb_first_stop = 1;
        }
    }

    *out = own;
    return NULL;
}

static ShadowThread *alloc_shadow_thread(LinuxGuestThread *thread, LinuxEngineSpace *space) {
    ShadowThread *st = shadow_of(thread);
    if (st) return st;
    if (posix_memalign((void **)&st, 64, sizeof(*st)) != 0 || !st) return NULL;
    memset(st, 0, sizeof(*st));
    st->owner = thread;
    st->space = space;
    st->arch.fixed_bias = engine.fixed_bias;
    st->arch.tls = thread->guest_fs;
    thread->engine_state = st;
    return st;
}

static int shadow_attach(LinuxGuestThread *thread, LinuxEngineSpace *space, void *dispatch_top) {
    int err = linux_thread_prepare(thread);
    if (err) return err;
    ShadowThread *st = alloc_shadow_thread(thread, space);
    if (!st) {
        linux_thread_release(thread);
        return -LINUX_ENOMEM;
    }
    st->owner = thread;
    st->space = space;
    st->dispatch_top = dispatch_top;
    st->arch.dispatch_sp = dispatch_top;
    st->arch.fixed_bias = engine.fixed_bias;
    st->arch.tls = thread->guest_fs;

    lock_engine_state();
    aarch64_shadow_thread_attach(space->shadow, &st->arch);
    unlock_engine_state();
    return 0;
}

static void shadow_exec(LinuxEngineSpace *space) {
    lock_engine_state();
    aarch64_shadow_reset(space->shadow);
    unlock_engine_state();
}

static void shadow_start(LinuxGuestThread *thread, const LinuxProgram *program, GuestContext *regs) {
    ShadowThread *st = shadow_of(thread);
    engine.darwin_syscalls = program->darwin_macho ? 1 : 0;
    const char *pauth_opt = debug_option("shadow-pauth");
    if (pauth_opt && strcmp(pauth_opt, "soft") == 0) {
        aarch64_shadow_set_host_pauth(0);
    } else if (pauth_opt && strcmp(pauth_opt, "hw") == 0) {
        aarch64_shadow_set_host_pauth(1);
    } else {
#ifdef AT_HWCAP
        // Runtime PAuth environment sensing: passthrough hardware PAC when HWCAP_PACA (1<<30)
        // is present (Graviton3+, AmpereOne, Apple Silicon Linux VM), else fall back to ARMv8.0
        // software PAC strip (Raspberry Pi 4/5, Graviton2).
        aarch64_shadow_set_host_pauth((getauxval(AT_HWCAP) & (1UL << 30)) != 0);
#else
        aarch64_shadow_set_host_pauth(0);
#endif
    }
    if (program->darwin_macho) engine.isa.enforced = 0;
    memset(&st->arch.saved_v, 0, sizeof(st->arch.saved_v));
    GuestContext initial = {.sp = program->sp, .pc = program->entry};
    st->start_pc = aarch64_shadow_load_context(&st->arch, &initial);
    st->arch.tls = 0;
    thread->guest_fs = 0;
    if (regs) aarch64_shadow_save_context(regs, &st->arch, st->start_pc);
}

static int shadow_clone(LinuxGuestThread *parent, LinuxGuestThread *child, uint64_t stack) {
    ShadowThread *pst = shadow_of(parent);
    ShadowThread *cst = alloc_shadow_thread(child, pst->space);
    if (!cst) return -LINUX_ENOMEM;
    GuestContext regs;
    aarch64_shadow_save_context(&regs, &pst->arch, pst->start_pc);
    cst->start_pc = aarch64_shadow_load_context(&cst->arch, &regs);
    cst->arch.saved_x[0] = 0;
    if (stack) aarch64_set_guest_sp(&cst->arch, stack);
    cst->arch.tls = child->guest_fs;
    return 0;
}

void linux_shadow_aarch64_load_context(LinuxGuestThread *thread, const GuestContext *regs, uint64_t tls) {
    ShadowThread *st = shadow_of(thread);
    if (!st || !regs) return;
    memset(&st->arch.saved_v, 0, sizeof(st->arch.saved_v));
    st->start_pc = aarch64_shadow_load_context(&st->arch, regs);
    st->arch.tls = tls;
    thread->guest_fs = tls;
}

static int shadow_fork(LinuxGuestThread *parent, LinuxGuestThread *child, LinuxEngineSpace *space, uint64_t stack) {
    ShadowThread *pst = shadow_of(parent);
    ShadowThread *cst = alloc_shadow_thread(child, space);
    if (!cst) return -LINUX_ENOMEM;
    lock_engine_state();
    aarch64_shadow_fork_space(space->shadow, pst->space->shadow);
    unlock_engine_state();
    aarch64_shadow_thread_fork(&cst->arch, &pst->arch, space->shadow, stack);
    cst->arch.saved_x[0] = 0;
    cst->arch.tls = child->guest_fs;
    cst->start_pc = pst->start_pc;
    return 0;
}

static void shadow_close(LinuxEngineSpace *space) {
    exec_hooks_set(&space->address_space->memory, NULL, NULL);
    lock_engine_state();
    aarch64_shadow_close(space->shadow);
    space->address_space = NULL;
    space->closed = 1;
    unlock_engine_state();
}

static void shadow_resume(LinuxGuestThread *thread) {
    ShadowThread *st = shadow_of(thread);
    uint64_t pc = st->start_pc;
    lock_engine();
    if (engine.gdb_first_stop) {
        engine.gdb_first_stop = 0;
        aarch64_shadow_gdb_stop_locked(st->space->shadow, &st->arch, &pc, SIGTRAP, 0, thread->task);
    }
    uintptr_t shadow = aarch64_shadow_enter_locked(st->space->shadow, &st->arch, pc);
    unlock_engine();
    if (!shadow) fatal_signal(pc, pc, SIGSEGV, "invalid continuation PC");
    aarch64_shadow_enter_asm(&st->arch, shadow);
}

static int shadow_restore(LinuxGuestThread *thread, const unsigned char *record, size_t size) {
    ShadowThread *st = shadow_of(thread);
    int err = aarch64_shadow_thread_restore(&st->arch, record, size, thread->guest_fs, &st->start_pc);
    return err ? -LINUX_EINVAL : 0;
}

static void shadow_detach(LinuxGuestThread *thread) {
    ShadowThread *st = shadow_of(thread);
    if (st) {
        lock_engine_state();
        aarch64_shadow_thread_exit(&st->arch);
        unlock_engine_state();
        free(st);
        thread->engine_state = NULL;
    }
    linux_thread_release(thread);
}

static void shadow_forget(LinuxGuestThread *thread) {
    ShadowThread *st = shadow_of(thread);
    if (st) {
        free(st);
        thread->engine_state = NULL;
    }
    linux_thread_forget(thread);
}

static void shadow_kick(LinuxGuestThread *thread) { linux_thread_kick(thread); }

static void shadow_interrupted(LinuxGuestThread *thread, void *context) {
    linux_thread_steer_host_call(context);
    ShadowThread *st = thread ? shadow_of(thread) : NULL;
    if (!st || !st->space || !context) return;
    ucontext_t *uc = (ucontext_t *)context;
    uint64_t guest_pc = 0;
    int in_bank = 0;
    if (aarch64_shadow_find_exact(st->space->shadow, (uintptr_t)uc->uc_mcontext.pc, &guest_pc, &in_bank)) {
        st->arch.trap_arg = guest_pc;
        uc->uc_mcontext.pc = (unsigned long long)(uintptr_t)aarch64_shadow_async_signal_trampoline;
    }
}

static int64_t shadow_arch_prctl(LinuxGuestThread *thread, uint64_t code, uint64_t argument) {
    (void)thread, (void)code, (void)argument;
    return -LINUX_ENOSYS;
}

static void shadow_thread_bases(LinuxGuestThread *thread, int set, uint64_t base[2]) {
    ShadowThread *st = shadow_of(thread);
    if (set) {
        thread->guest_fs = base[0];
        if (st) st->arch.tls = base[0];
    } else {
        base[0] = st ? st->arch.tls : thread->guest_fs;
        base[1] = 0;
    }
}

const LinuxEngine linux_shadow_engine = {
    .name = "aarch64-shadow",
    .init = shadow_init,
    .open = shadow_open,
    .attach = shadow_attach,
    .exec = shadow_exec,
    .start = shadow_start,
    .clone = shadow_clone,
    .fork = shadow_fork,
    .close = shadow_close,
    .resume = shadow_resume,
    .restore = shadow_restore,
    .detach = shadow_detach,
    .forget = shadow_forget,
    .kick = shadow_kick,
    .interrupted = shadow_interrupted,
    .arch_prctl = shadow_arch_prctl,
    .thread_bases = shadow_thread_bases,
};

const DebugOptionInfo linux_shadow_debug_options[] = {
    {"shadow-pauth", "auto|hw|soft",
     "control AArch64 PAC handling (auto detects HWCAP_PACA, hw passes through, soft uses ARMv8.0 strip)"},
    {"shadow-faults", NULL, "log synchronous guest faults caught by the AArch64 shadow engine"},
    {NULL, NULL, NULL},
};

void linux_shadow_share_reserve(const char *program, const LinuxShadowShare *settings,
                                struct KernelCodeShareArea *area) {
    (void)program, (void)settings, (void)area;
}

void linux_shadow_share_keep(void) {}
