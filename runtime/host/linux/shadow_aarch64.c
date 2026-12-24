// The Linux AArch64 shadow engine (host/linux/engine.h): runs AArch64 Linux guest processes on an
// AArch64 Linux host through engine/shadow/aarch64.h.

#include "engine.h"
#include "darwin_host.h"
#include "shadow_share.h"
#include "snapshot_lazy.h"
#include "syscall_filter.h"

#include "abi/aarch64/context.h"
#include "arch/aarch64/insn_isa.h"
#include "core/event/kernel_lock.h"
#include "core/host_sync.h"
#include "core/instance/code_share.h"
#include "core/instance/instance.h"
#include "core/task/clock.h"
#include "core/task/image.h"
#include "core/linux_errno.h"
#include "core/task/exec_hooks.h"
#include "core/task/task.h"
#include "core/util/debug_options.h"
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
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

struct LinuxEngineSpace {
    AArch64ShadowSpace *shadow;
    LinuxAddressSpace *address_space;
    AArch64ShadowHost host;
    int darwin_syscalls;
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
    if (mm) kernel_rwlock_read_lock(mm);
    pthread_mutex_lock(&engine.lock);
    held_mm = mm;
}

static void unlock_engine(void) {
    KernelRwLock *mm = held_mm;
    held_mm = NULL;
    pthread_mutex_unlock(&engine.lock);
    if (mm) kernel_rwlock_read_unlock(mm);
}

static int trylock_engine(void) {
    KernelRwLock *mm = engine_mm();
    if (mm && !kernel_rwlock_try_read_lock(mm)) return 0;
    if (pthread_mutex_trylock(&engine.lock) != 0) {
        if (mm) kernel_rwlock_read_unlock(mm);
        return 0;
    }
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
    unsigned char *writable = linux_shadow_share_writable(destination);
    if (writable) {
        memcpy(writable, source, size);
        __builtin___clear_cache((char *)writable, (char *)writable + size);
    } else {
        memcpy(destination, source, size);
    }
    __builtin___clear_cache((char *)destination, (char *)destination + size);
}

static void patch_code(uint32_t *site, uint32_t instruction) {
    unsigned char *writable = linux_shadow_share_writable(site);
    if (writable) {
        __atomic_store_n((uint32_t *)writable, instruction, __ATOMIC_RELEASE);
        __builtin___clear_cache((char *)writable, (char *)writable + sizeof(uint32_t));
    } else {
        __atomic_store_n(site, instruction, __ATOMIC_RELEASE);
    }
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
    LinuxGuestThread *cur = linux_thread_current();
    const char *comm = (cur && cur->task) ? cur->task->comm : "?";
    int pid = (cur && cur->task && cur->task->process) ? cur->task->process->pid : 0;
    uint32_t insn = 0;
    uint64_t lr = 0, x0 = 0, x1 = 0, x8 = 0, sp = 0;
    char msg[128] = "";
    ShadowThread *st = cur ? (ShadowThread *)cur->engine_state : NULL;
    if (st && st->space && st->space->address_space) {
        const GuestMemory *mem = &st->space->address_space->memory;
        (void)guest_copy_in(mem, guest_pc, &insn, sizeof(insn));
        lr = st->arch.saved_x[30];
        x0 = st->arch.saved_x[0];
        x1 = st->arch.saved_x[1];
        x8 = st->arch.saved_x[8];
        sp = st->arch.saved_sp;
        uint64_t cands[3] = {x0, x1, x8};
        for (int i = 0; i < 3; ++i) {
            if (cands[i] > 0x10000 && !guest_copy_string(mem, cands[i], msg, sizeof(msg))) {
                int ok = msg[0] >= 0x20 && msg[0] < 0x7f;
                for (int j = 0; ok && msg[j]; ++j)
                    if ((unsigned char)msg[j] < 0x09 || (unsigned char)msg[j] > 0x7e) ok = 0;
                if (ok && msg[3]) break;
            }
            msg[0] = '\0';
        }
        uint64_t sp8 = 0, sp28 = 0;
        char cls_name[128] = "";
        if (!guest_copy_in(mem, sp + 8, &sp8, sizeof(sp8)) && sp8 > 0x10000)
            (void)guest_copy_string(mem, sp8, cls_name, sizeof(cls_name));
        (void)guest_copy_in(mem, sp + 0x28, &sp28, sizeof(sp28));
        dprintf(STDERR_FILENO, "vmia: [%s:%d] stopped at %#llx (addr %#llx) insn=%#010x lr=%#llx sp=%#llx sp28=%#llx x0=%#llx x1=%#llx cls=\"%s\" msg=\"%s\": %s\n",
                comm, pid, (unsigned long long)guest_pc, (unsigned long long)address, insn,
                (unsigned long long)lr, (unsigned long long)sp, (unsigned long long)sp28,
                (unsigned long long)x0, (unsigned long long)x1,
                cls_name, msg, reason ? reason : "fatal");
        _exit(128 + (signal & 0x7f));
    }
    dprintf(STDERR_FILENO, "vmia: [%s:%d] stopped at %#llx (addr %#llx) insn=%#010x lr=%#llx sp=%#llx x0=%#llx x1=%#llx msg=\"%s\": %s\n",
            comm, pid, (unsigned long long)guest_pc, (unsigned long long)address, insn,
            (unsigned long long)lr, (unsigned long long)sp, (unsigned long long)x0, (unsigned long long)x1,
            msg, reason ? reason : "fatal");
    _exit(128 + (signal & 0x7f));
}

static void safe_point_cb(AArch64ThreadState *state, GuestContext *regs, const KernelGuestFault *fault) {
    ShadowThread *st = (ShadowThread *)state;
    LinuxGuestThread *owner = st->owner;
    if (st->space && st->space->darwin_syscalls && fault && linux_trace_mask()) {
        uint32_t insn = 0;
        if (st->space->address_space)
            (void)guest_copy_in(&st->space->address_space->memory, regs->pc, &insn, sizeof(insn));
        dprintf(STDERR_FILENO, "[darwin-sp-fault %s:%d] sig=%d code=%d pc=%#llx addr=%#llx insn=%#010x lr=%#llx\n",
                owner->task->comm, owner->task->process->pid, fault->signal, fault->code,
                (unsigned long long)regs->pc, (unsigned long long)fault->address, insn,
                (unsigned long long)regs->x[30]);
    }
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
            if (space->darwin_syscalls && linux_trace_mask()) {
                AArch64ThreadState *st_dbg = (AArch64ThreadState *)(uintptr_t)uc->uc_mcontext.regs[28];
                dprintf(STDERR_FILENO, "[darwin-fault] sig=%d code=%d addr=%p guest_pc=%#llx host_pc=%#llx sp=%#llx x0=%#llx\n",
                        signal, info->si_code, info->si_addr, (unsigned long long)guest_pc,
                        (unsigned long long)uc->uc_mcontext.pc,
                        (unsigned long long)(st_dbg ? st_dbg->saved_sp : 0),
                        (unsigned long long)uc->uc_mcontext.regs[0]);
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
    if (context) {
        ucontext_t *uc = (ucontext_t *)context;
        dprintf(STDERR_FILENO, "[darwin-host-fault p=%d] sig=%d code=%d addr=%p host_pc=%#llx lr=%#llx sp=%#llx ref=%p\n",
                st && st->owner && st->owner->task && st->owner->task->process ? st->owner->task->process->pid : -1,
                signal, info->si_code, info->si_addr, (unsigned long long)uc->uc_mcontext.pc,
                (unsigned long long)uc->uc_mcontext.regs[30], (unsigned long long)uc->uc_mcontext.sp,
                (void *)&aarch64_shadow_handle_syscall);
    }
    struct sigaction def = {.sa_handler = SIG_DFL};
    sigemptyset(&def.sa_mask);
    sigaction(signal, &def, NULL);
    linux_signal_self(signal); // not raise(): tkill is on neither filter (syscall_filter.h)
}

void linux_aarch64_shadow_set_darwin(LinuxEngineSpace *space, int darwin) {
    if (!space) return;
    lock_engine_state();
    space->darwin_syscalls = darwin ? 1 : 0;
    if (darwin) {
        engine.isa.enforced = 0;
        engine.cpu.baseline = GUEST_CPU_HOST;
    }
    unlock_engine_state();
}

static uintptr_t handle_darwin_syscall(ShadowThread *st, AArch64ThreadState *arch_state, uint64_t next_pc) {
    KernelTask *task = st->owner->task;
    int64_t number = (int64_t)arch_state->saved_x[16];
    uint64_t second_result = arch_state->saved_x[1];
    DarwinThreadStart continuation = {0};

    GuestContext regs;
    aarch64_shadow_save_context(&regs, arch_state, next_pc);
    GuestContext *prev_regs = task->regs;
    task->regs = &regs;

    kernel_current = task;
    atomic_store(&st->owner->interrupted, 0);

    GuestSyscallResult result = kernel_darwin_syscall(task, linux_darwin_host(), number, arch_state->saved_x,
                                                      &arch_state->tls, &second_result, &continuation);
    task->regs = prev_regs;
    if ((number == 5 || number == 398) && result.value >= 0)
        linux_darwin_record_open(task, (int)result.value, arch_state->saved_x[0]);
    else if ((number == 463 || number == 464) && result.value >= 0)
        linux_darwin_record_open(task, (int)result.value, arch_state->saved_x[1]);
    if (linux_trace_mask()) {
        if ((number == 5 || number == 33 || number == 398 || number == 244) &&
            (number == 244 || result.value < 0)) {
            uint64_t paddr = number == 244 ? arch_state->saved_x[1] : arch_state->saved_x[0];
            char pbuf[128] = {0};
            for (size_t i = 0; i < sizeof(pbuf) - 1; ++i) {
                char c = 0;
                if (guest_copy_in(task->process->memory, paddr + i, &c, 1) || !c) break;
                pbuf[i] = c;
            }
            dprintf(STDERR_FILENO, "[darwin-sys p=%d] num=%lld(\"%s\",x0=%#llx,x1=%#llx,x2=%#llx) pc=%#llx -> %lld\n",
                    task->process->pid, (long long)number, pbuf, (unsigned long long)arch_state->saved_x[0],
                    (unsigned long long)arch_state->saved_x[1], (unsigned long long)arch_state->saved_x[2],
                    (unsigned long long)(next_pc - 4), (long long)result.value);
        } else {
            dprintf(STDERR_FILENO, "[darwin-sys p=%d] num=%lld(x0=%#llx,x1=%#llx,x2=%#llx) pc=%#llx -> %lld (exit=%d)\n",
                    task->process->pid, (long long)number, (unsigned long long)arch_state->saved_x[0],
                    (unsigned long long)arch_state->saved_x[1], (unsigned long long)arch_state->saved_x[2],
                    (unsigned long long)(next_pc - 4), (long long)result.value, result.exited);
        }
    }
    if (result.exited == GUEST_EXIT_THREAD) {
        pthread_exit(NULL);
    }
    if (result.exited) {
        if (debug_option("shadow-stats") && st->space && st->space->shadow) {
            char sbuf[1024];
            size_t n = aarch64_shadow_format_stats(st->space->shadow, sbuf, sizeof(sbuf));
            if (n) dprintf(STDERR_FILENO, "vmia-aarch64-shadow [%s:%d]: %s\n", task->comm, task->process->pid, sbuf);
        }
        _exit((int)result.value & 0xff);
    }

    if (regs.pc != next_pc) {
        // execve / posix_spawn child replaced the image and populated regs with the new entry state.
        next_pc = aarch64_shadow_load_context(arch_state, &regs);
        lock_engine();
        uintptr_t shadow = aarch64_shadow_enter_locked(st->space->shadow, arch_state, next_pc);
        unlock_engine();
        if (!shadow) fatal_signal(next_pc, next_pc, SIGSEGV, "invalid Darwin exec entry PC");
        return shadow;
    }

    const uint64_t carry = UINT64_C(1) << 29;
    if (result.value == -LINUX_ERESTARTNOINTR) {
        if (number == 368 && arch_state->saved_x[0] == 0x100) {
            arch_state->saved_x[0] = 0x40;
            arch_state->saved_x[1] = 0;
            arch_state->saved_x[2] = 0;
        }
        next_pc -= 4;
    } else if (number < 0) {
        arch_state->saved_x[0] = result.value < 0 ? (uint64_t)(uint32_t)DARWIN_KERN_NOT_SUPPORTED : (uint64_t)result.value;
    } else if ((number == 515 || number == 516 || number == 544) && (arch_state->saved_x[0] & 0x1000000u)) {
        arch_state->saved_nzcv &= ~carry;
        arch_state->saved_x[0] = result.value < 0 ? (uint64_t)-(int64_t)darwin_abi_errno((int)-result.value)
                                                  : (uint64_t)result.value;
    } else if (result.value < 0) {
        arch_state->saved_nzcv |= carry;
        arch_state->saved_x[0] = (uint64_t)darwin_abi_errno((int)-result.value);
    } else {
        arch_state->saved_nzcv &= ~carry;
        arch_state->saved_x[0] = (uint64_t)result.value;
        arch_state->saved_x[1] = second_result;
    }

    if (continuation.pc) {
        aarch64_set_guest_sp(arch_state, continuation.sp);
        arch_state->tls = continuation.tls;
        for (int i = 0; i < 6; ++i) arch_state->saved_x[i] = continuation.registers[i];
        next_pc = continuation.pc;
    }

    lock_engine();
    uintptr_t shadow = aarch64_shadow_enter_locked(st->space->shadow, arch_state, next_pc);
    unlock_engine();
    if (!shadow) fatal_signal(next_pc, next_pc, SIGSEGV, "invalid Darwin continuation PC");
    return shadow;
}

// ---- Syscall entry from translated AArch64 code -------------------------------------------------

uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *arch_state, uint64_t next_pc) {
    ShadowThread *st = (ShadowThread *)arch_state;
    lock_engine();
    aarch64_shadow_leave_locked(arch_state);
    unlock_engine();

    if (st->space && st->space->darwin_syscalls)
        return handle_darwin_syscall(st, arch_state, next_pc);

    GuestContext regs;
    aarch64_shadow_save_context(&regs, arch_state, next_pc);
    st->start_pc = next_pc;
    // Entering the kernel answers any pending kick so host calls inside this syscall do not
    // spin on -EINTR; after the syscall returns, if a kick arrived in the meantime, run a
    // safe point so pending signals / freeze requests are delivered promptly.
    atomic_store(&st->owner->interrupted, 0);
    GuestSyscall call = {
        .number = regs.x[8],
        .args = {regs.x[0], regs.x[1], regs.x[2], regs.x[3], regs.x[4], regs.x[5]},
        .regs = &regs,
    };
    engine.handler(st->owner, &call);
    if (atomic_exchange(&st->owner->interrupted, 0)) engine.safe_point(st->owner, &regs, NULL);
    uint64_t pc = aarch64_shadow_load_context(arch_state, &regs);

    lock_engine();
    uintptr_t shadow = aarch64_shadow_enter_locked(st->space->shadow, arch_state, pc);
    unlock_engine();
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

// ---- Shared banks (host/linux/shadow_share.h) ---------------------------------------------------

static int shared_headers(unsigned char *base, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        void *at = base + i * (size_t)SHADOW_SHARED_BANK_BYTES;
        if (mmap(at, SHADOW_SHARED_HEADER_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
            return -1;
    }
    return 0;
}

const LinuxShadowShareLayout linux_shadow_share_layout = {
    .name = "vmia-aarch64-shadow",
    .code_end = SHADOW_SHARED_BANK_BYTES,
    .cell_bytes = 0,
    .empty_cell = 0,
    .map_headers = shared_headers,
    .code_failure = NULL,
};

static void shadow_mapped_file(LinuxEngineSpace *space, uint64_t start, uint64_t size, uint64_t offset,
                               const ShadowFileIdentity *file) {
    if (!space || !space->shadow || !file) return;
    lock_engine_state();
    aarch64_shadow_mapped_file(space->shadow, start, size, offset, file);
    unlock_engine_state();
}

// ---- LinuxEngine implementation -----------------------------------------------------------------

static const char *shadow_init(const LinuxEngineConfig *config) {
    engine.handler = config->handler;
    engine.safe_point = config->safe_point;
    engine.sent_signal = config->sent_signal;
    engine.cpu = config->cpu;
    engine.isa = config->isa;
    linux_shadow_share_start(config);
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

    const ShadowSharedBanks *banks = found ? found->host.shared : linux_shadow_share_take(space);
    AArch64ShadowHost host = {
        .monotonic_ns = host_clock_monotonic_ns, // the engine's pace: the host's clock
        .memory = &space->memory,
        .window = space->memory.window,
        .fixed_bias = &engine.fixed_bias,
        .redirect_low_window = &engine.redirect_low_window,
        .cpu = &engine.cpu,
        .isa = &engine.isa,
        .shared = banks,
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
    own->host.darwin_syscalls = &own->darwin_syscalls;
    own->shadow = aarch64_shadow_init(&own->host);
    if (!own->shadow) {
        linux_shadow_share_release(banks);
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
    if (space->darwin_syscalls) {
        aarch64_shadow_forked(space->shadow, 1);
        aarch64_shadow_share_reattach(space->shadow);
    } else {
        aarch64_shadow_reset(space->shadow);
    }
    unlock_engine_state();
}

static void shadow_start(LinuxGuestThread *thread, const LinuxProgram *program, GuestContext *regs) {
    ShadowThread *st = shadow_of(thread);
    if (st->space && st->space->darwin_syscalls && linux_trace_mask()) {
        dprintf(STDERR_FILENO, "[darwin-start] entry=%#llx sp=%#llx\n",
                (unsigned long long)program->entry, (unsigned long long)program->sp);
    }
    memset(&st->arch.saved_v, 0, sizeof(st->arch.saved_v));
    GuestContext initial = {.sp = program->sp, .pc = program->entry};
    st->start_pc = aarch64_shadow_load_context(&st->arch, &initial);
    st->arch.tls = 0;
    thread->guest_fs = 0;
    if (regs) aarch64_shadow_save_context(regs, &st->arch, st->start_pc);
}

int linux_aarch64_shadow_darwin_thread(LinuxGuestThread *parent, LinuxGuestThread *child,
                                       uint64_t pc, uint64_t sp, uint64_t tls, const uint64_t regs[6]) {
    ShadowThread *pst = shadow_of(parent);
    if (!pst) return -LINUX_EINVAL;
    ShadowThread *cst = alloc_shadow_thread(child, pst->space);
    if (!cst) return -LINUX_ENOMEM;
    memset(&cst->arch.saved_x, 0, sizeof(cst->arch.saved_x));
    memset(&cst->arch.saved_v, 0, sizeof(cst->arch.saved_v));
    for (int i = 0; i < 6; ++i) cst->arch.saved_x[i] = regs[i];
    void *host_sp = pst->space->address_space ? guest_memory_data(&pst->space->address_space->memory, sp) : NULL;
    cst->arch.saved_sp = host_sp ? (uint64_t)(uintptr_t)host_sp : sp;
    cst->arch.tls = tls;
    cst->start_pc = pc;
    child->guest_fs = tls;
    return 0;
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
    if (atomic_exchange(&thread->interrupted, 0)) {
        GuestContext regs;
        aarch64_shadow_save_context(&regs, &st->arch, pc);
        engine.safe_point(thread, &regs, NULL);
        pc = aarch64_shadow_load_context(&st->arch, &regs);
        st->start_pc = pc;
    }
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
    .mapped_file = shadow_mapped_file,
};

const DebugOptionInfo linux_shadow_debug_options[] = {
    {"shadow-stats", NULL, "print the engine's counters"},
    {"shadow-trace", NULL, "report what the engine translates, shares and keeps"},
    {"shadow-no-share", NULL, "the instance's processes share no translations, and keep none"},
    {"no-translation-cache", NULL, "take and keep no translations between instances"},
    {"translation-cache-limit", "BYTES", "the most one program's kept translations may take"},
    {NULL, NULL, NULL},
};
