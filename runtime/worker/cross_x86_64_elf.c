#include "worker/cross_x86_64_elf.h"

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "abi/isa_policy.h"
#include "abi/x86_64/unmap_exit.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/insn_isa.h"
#include "arch/x86_64/lift.h"
#include "core/event/futex.h"
#include "core/event/kernel_lock.h"
#include "core/fd/sys_file.h"
#include "core/instance/object.h"
#include "core/linux_errno.h"
#include "core/mm/gap_tree.h"
#include "core/mm/mm.h"
#include "core/task/exec_hooks.h"
#include "core/task/guest_thread.h"
#include "core/task/seccomp.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/vfork.h"
#include "core/util/cache_budget.h"
#include "core/util/debug_options.h"

#if defined(__APPLE__) && defined(__aarch64__)
#include "arch/ir/emit_aarch64.h"
#include "host/darwin/fixed_native.h"
#include "host/posix/errno_map.h"
#include <errno.h>
#include <fcntl.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <setjmp.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
    X86_USER_CS = 0x33,
    X86_USER_SS = 0x2b,
    X86_ARCH_SET_GS = 0x1001,
    X86_ARCH_SET_FS = 0x1002,
    X86_ARCH_GET_FS = 0x1003,
    X86_ARCH_GET_GS = 0x1004,
};

static void set_err(char *buf, size_t cap, const char *msg) {
    if (buf && cap) snprintf(buf, cap, "%s", msg);
}

static uint64_t host_tsc(void *ctx) {
    (void)ctx;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static int guest_fault_kind(const GuestMemory *mem, uint64_t addr, size_t size, unsigned req) {
    size_t ok = guest_memory_prefix(mem, (GuestAddress){addr}, size, req);
    uint64_t bad = addr + ok;
    size_t idx = 0;
    if (mm_find_region(mem, bad, &idx)) return IR_FAULT_ACCERR;
    if (mem->stack.size && bad >= mem->stack.start.value && bad - mem->stack.start.value < mem->stack.size)
        return IR_FAULT_ACCERR;
    return IR_FAULT_MAPERR;
}

static int guest_ir_read(void *ctx, uint64_t addr, void *out, size_t size) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    return guest_copy_in(mem, addr, out, size) == 0 ? 0 : guest_fault_kind(mem, addr, size, GUEST_READ);
}

static int guest_ir_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    return guest_copy_out(mem, addr, in, size) == 0 ? 0 : guest_fault_kind(mem, addr, size, GUEST_WRITE);
}

static void *guest_page_host(void *ctx, uint64_t page_addr, int write, int *cow_split) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    unsigned req = write ? (GUEST_READ | GUEST_WRITE) : GUEST_READ;
    if (write && mem->paged && cow_split) *cow_split = 1;
    if (guest_memory_ready(mem, page_addr, 4096u) != 0) return NULL;
    if (guest_memory_piece_prefix(mem, (GuestAddress){page_addr}, 4096u, req) < 4096u) return NULL;
    return guest_memory_data(mem, page_addr);
}

static size_t clamp_size_t(uint64_t n) {
    return n > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)n;
}

static int guest_extent_host(void *ctx, uint64_t addr, IrJitExtent *out, int *is_stack) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    if (!mem || !out || !is_stack || mem->paged || mem->lazy || mem->swap) return 0;

    const GuestRegion *r = NULL;
    int stk = 0;
    if (mem->stack.size && addr >= mem->stack.start.value &&
        addr - mem->stack.start.value < mem->stack.size) {
        r = &mem->stack;
        stk = 1;
    } else {
        size_t idx = 0;
        if (!mm_find_region(mem, addr, &idx)) return 0;
        r = guest_region_at(mem, idx);
    }

    if ((r->permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC)) != (GUEST_READ | GUEST_WRITE))
        return 0;
    if ((r->permissions & GUEST_SHARED) && r->mapping.file) return 0;
    if (r->size < 4096u || r->size > UINT64_MAX - r->start.value) return 0;

    uint64_t r_start = r->start.value;
    uint64_t r_end = r_start + r->size;
    if (addr < r_start || addr >= r_end) return 0;

    uint64_t p_start = r_start;
    uint64_t p_end = 0;
    size_t first_piece = guest_memory_piece(mem, r_start, clamp_size_t(r_end - r_start));
    if (first_piece == 0) return 0;
    if (addr - r_start < (uint64_t)first_piece) {
        p_end = r_start + (uint64_t)first_piece;
    } else {
        size_t tail = guest_memory_piece(mem, addr, clamp_size_t(r_end - addr));
        if (tail == 0) return 0;
        p_end = addr + (uint64_t)tail;
        uint64_t lo = r_start + (uint64_t)first_piece;
        uint64_t hi = addr;
        while (lo < hi) {
            uint64_t mid = lo + ((hi - lo) >> 1);
            if ((mid & ~UINT64_C(0xfff)) > lo) mid &= ~UINT64_C(0xfff);
            size_t mp = guest_memory_piece(mem, mid, clamp_size_t(p_end - mid));
            if (mp == 0) return 0;
            if (mid + (uint64_t)mp == p_end) hi = mid;
            else lo = mid + (uint64_t)mp;
        }
        p_start = lo;
    }

    uint64_t span = p_end - p_start;
    if (span < 4096u) return 0;
    uintptr_t host_ptr = (uintptr_t)guest_memory_data(mem, p_start);
    if (!host_ptr) return 0;
    out->base = p_start;
    out->limit256 = span - IR_JIT_ENV_MAX_SPAN;
    out->delta = host_ptr - (uintptr_t)p_start;
    out->end = p_end;
    *is_stack = stk;
    return 1;
}

static size_t guest_read_code(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    size_t avail = guest_memory_prefix(mem, (GuestAddress){pc}, max, GUEST_EXEC);
    if (avail == 0) return 0;
    guest_memory_read(mem, pc, out, avail);
    return avail;
}

static int guest_code_writable(void *ctx, uint64_t pc, size_t len) {
    const GuestMemory *mem = (const GuestMemory *)ctx;
    if (len == 0) return 0;
    if (len > UINT64_MAX - pc) return 1;
    size_t page = mem->page_size ? mem->page_size : 4096u;
    for (uint64_t at = pc & ~(uint64_t)(page - 1u); at < pc + len; at += page) {
        uint64_t probe = at < pc ? pc : at;
        size_t idx = 0;
        if (!mm_find_region(mem, probe, &idx)) {
            if (mem->stack.size && probe >= mem->stack.start.value && probe - mem->stack.start.value < mem->stack.size) {
                if (mem->stack.permissions & (GUEST_WRITE | GUEST_SHARED)) return 1;
                continue;
            }
            return 1;
        }
        if (guest_region_at(mem, idx)->permissions & (GUEST_WRITE | GUEST_SHARED)) return 1;
        if (at > UINT64_MAX - page) break;
    }
    return 0;
}

#if defined(__APPLE__) && defined(__aarch64__)
static const GuestIsaPolicy *darwin_x64_isa_policy(void);
#endif

static int guest_lift_x64(void *ctx, IrBlock *b, uint64_t pc) {
    X86LiftSource src = {.ctx = ctx, .fetch = guest_read_code};
    X86LiftOptions opt = {
        .max_insns = 64,
        .no_optimize = 0,
        .superblock = 1,
        .inline_float = 1,
        .stop_at_call = 1,
#if defined(__APPLE__) && defined(__aarch64__)
        .policy = darwin_x64_isa_policy(),
#endif
    };
    return x86_lift_block(b, pc, &src, &opt);
}

static int is_mm_syscall(uint64_t nr) {
    // Linux x86-64: mmap(9), mprotect(10), munmap(11), brk(12), mremap(25), madvise(28), shmat(30), shmdt(67).
    return nr == 9 || nr == 10 || nr == 11 || nr == 12 || nr == 25 || nr == 28 || nr == 30 || nr == 67;
}

static void save_x64_context(const X86CpuState *st, const GuestCpuModel *cpu,
                             unsigned char xsave[X86_CPU_XSAVE_BYTES], GuestContext *regs) {
    *regs = (GuestContext){
        .xsave = xsave,
        .xsave_size = X86_CPU_XSAVE_BYTES,
        .xsave_features = x86_cpu_xsave_features(cpu, X86_CPU_XSAVE_BYTES),
        .cs = X86_USER_CS,
        .ss = X86_USER_SS,
    };
    memset(xsave + 512, 0, 64);
    x86_cpu_state_save(st, regs);
}

int cross_x86_64_elf_run_task(KernelTask *task, GuestMemory *memory, uint64_t entry, uint64_t sp,
                              const IrJitExecOps *exec_ops, IrJitEmitFn emit_fn,
                              void *jit_arena, size_t jit_arena_cap,
                              char *err_buf, size_t err_cap) {
    if (!task || !task->process || !memory || !emit_fn || !jit_arena || jit_arena_cap < 4096u) {
        set_err(err_buf, err_cap, "cross-x86_64: invalid runner arguments");
        return 125;
    }

    GuestCpuModel cpu;
    int baseline = (int)guest_cpu_default_baseline(GUEST_X86_64);
    const char *cpu_err = guest_cpu_model_init(&cpu, GUEST_X86_64, baseline, NULL, NULL);
    if (cpu_err) {
        set_err(err_buf, err_cap, cpu_err);
        return 125;
    }

    X86CpuEnv env = {
        .cpu = &cpu,
        .host_cpuid = NULL,
        .tsc = host_tsc,
        .ctx = NULL,
    };
    X86CpuState st;
    x86_cpu_state_init(&st, &env);
    st.rip = entry;
    st.gpr[X86_RSP] = sp;
    _Alignas(64) unsigned char xsave[X86_CPU_XSAVE_BYTES];
    memset(xsave, 0, sizeof(xsave));

    IrJit jit;
    if (ir_jit_init(&jit, emit_fn, (uint8_t *)jit_arena, jit_arena_cap, exec_ops, 12) != 0) {
        set_err(err_buf, err_cap, "cross-x86_64: cannot initialize IR JIT");
        return 125;
    }
    ir_jit_enable_fast(&jit, memory, guest_page_host);
    ir_jit_set_extent_host(&jit, guest_extent_host);

    _Atomic uint64_t map_gen = 1;
    IrMemory ir_mem = {
        .ctx = memory,
        .delta = 0,
        .limit = 0,
        .read = guest_ir_read,
        .write = guest_ir_write,
        .paged = NULL,
    };
    IrCacheHost host = {
        .ctx = memory,
        .guest = &x86_ir_guest,
        .read_code = guest_read_code,
        .same_code = NULL,
        .lift = guest_lift_x64,
        .generation = &map_gen,
        .writable = guest_code_writable,
        .owner = 1,
    };

    GuestMachine saved_machine = task->process->machine;
    const GuestAbi *saved_abi = task->process->abi;
    GuestAbi x64_abi = guest_abi_x86_64;
    if (memory->page_size) x64_abi.page_size = memory->page_size;
    KernelTask *saved_current = kernel_current;
    task->process->machine = GUEST_X86_64;
    task->process->abi = &x64_abi;
    (void)kernel_signal_set_cpu(task->process, &cpu);
    kernel_current = task;

    int exit_code = 125;
    for (;;) {
        IrExit ex;
        uint64_t ran = 0;
        if (ir_jit_run(&jit, &host, &st, &ir_mem, 4096, &ran, &ex) != 0) {
            set_err(err_buf, err_cap, "cross-x86_64: IR JIT execution failed");
            exit_code = 125;
            break;
        }
        if (ex.kind == IR_EXIT_JUMP) continue;

        if (ex.kind == IR_EXIT_SYSCALL) {
            uint64_t nr = st.gpr[X86_RAX];
            uint64_t a0 = st.gpr[X86_RDI];
            uint64_t a1 = st.gpr[X86_RSI];
            uint64_t a2 = st.gpr[X86_RDX];
            uint64_t a3 = st.gpr[10];
            uint64_t a4 = st.gpr[8];
            uint64_t a5 = st.gpr[9];

            if (nr == 158) {
                if (a0 == X86_ARCH_SET_FS) {
                    st.fs_base = a1;
                    st.gpr[X86_RAX] = 0;
                } else if (a0 == X86_ARCH_GET_FS) {
                    st.gpr[X86_RAX] = guest_copy_out(memory, a1, &st.fs_base, 8) == 0 ? 0 : (uint64_t)(int64_t)(-LINUX_EFAULT);
                } else if (a0 == X86_ARCH_SET_GS) {
                    st.gs_base = a1;
                    st.gpr[X86_RAX] = 0;
                } else if (a0 == X86_ARCH_GET_GS) {
                    st.gpr[X86_RAX] = guest_copy_out(memory, a1, &st.gs_base, 8) == 0 ? 0 : (uint64_t)(int64_t)(-LINUX_EFAULT);
                } else {
                    st.gpr[X86_RAX] = (uint64_t)(int64_t)(-LINUX_EINVAL);
                }
                continue;
            }

            if (nr == 56 || nr == 57 || nr == 58 || nr == 59 || nr == 101 || nr == 322 || nr == 435) {
                st.gpr[X86_RAX] = (uint64_t)(int64_t)(-LINUX_ENOSYS);
                continue;
            }

            GuestContext regs;
            save_x64_context(&st, &cpu, xsave, &regs);
            task->regs = &regs;
            GuestSyscall call = {
                .number = nr,
                .args = {a0, a1, a2, a3, a4, a5},
                .regs = &regs,
            };
            GuestSyscallResult result = linux_x86_64_syscall(task, &call);
            if (result.exited) {
                task->regs = NULL;
                kernel_lock_release(task);
                exit_code = (nr == 60 || nr == 231) ? (int)(a0 & 0xffu) : (int)(result.value & 0xffu);
                break;
            }
            task->regs = &regs;
            (void)kernel_syscall_exit(task, nr, result.value);
            task->regs = NULL;
            kernel_lock_release(task);
            x86_cpu_state_load(&st, &regs);
            if (is_mm_syscall(nr)) {
                atomic_fetch_add_explicit(&map_gen, 1, memory_order_release);
            }
            if (task->exiting) {
                exit_code = 0;
                break;
            }
            continue;
        }

        if (ex.kind == IR_EXIT_FAULT || ex.kind == IR_EXIT_TRAP) {
            x86_cpu_exit(&st, &ex);
            if (x86_cpu_fetch_faulted(&st)) x86_cpu_fetch_fault(&st, guest_memory_access_at(memory, st.exit_info[2]));
            int sig = (int)st.exit_info[0];
            if (sig > 0 && kernel_signal_delivers(task->process)) {
                GuestContext regs;
                save_x64_context(&st, &cpu, xsave, &regs);
                regs.trapno = st.exit_info[3] & 0xffffffffu;
                regs.error = st.exit_info[3] >> 32;
                regs.cr2 = (sig == 11 || sig == 7) ? st.exit_info[2] : 0;
                kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
                task->regs = &regs;
                kernel_signal_fault(task, sig, (int32_t)st.exit_info[1], st.exit_info[2]);
                task->regs = NULL;
                int ending = task->exiting || kernel_process_ending(task->process) >= 0;
                kernel_lock_release(task);
                if (ending) {
                    exit_code = 128 + sig;
                    break;
                }
                x86_cpu_state_load(&st, &regs);
                continue;
            }
        }

        if (err_buf && err_cap) {
            snprintf(err_buf, err_cap, "cross-x86_64: guest stopped (kind=%u trap=%u fault=%u rip=0x%llx addr=0x%llx)",
                     ex.kind, ex.trap, ex.fault, (unsigned long long)ex.pc, (unsigned long long)ex.info);
        }
        exit_code = 125;
        break;
    }

    kernel_current = saved_current;
    task->process->abi = saved_abi;
    task->process->machine = saved_machine;
    ir_jit_destroy(&jit);
    return exit_code;
}

#if defined(__APPLE__) && defined(__aarch64__)

// ---- Full Darwin macOS Apple Silicon `--engine ir-jit` x86-64 Linux Runtime ---------------------
//
// Runs unmodified dynamic & static x86-64 Linux ELFs (`PT_INTERP`, `/bin/sh` pipelines, `fork`,
// `vfork`, `execve`, `clone(CLONE_THREAD)` pthreads, `futex`, `rt_sigaction` / `rt_sigreturn` /
// `sigaltstack` / `SIGSEGV` fault delivery) inside Apple's App Sandbox with zero Rosetta 2
// dependency. Forked/vforked children live in independent 4 KiB `DARWIN_SPACE_SUBPAGES` address
// spaces via `core/task/inprocess.h`; threads run on dedicated OS pthreads, each owning a private
// `MAP_JIT` code cache + `IrJitFastCtx` synchronized across `mmap`/`munmap`/`mprotect`/`brk` via
// `ExecHooks.invalidate` (`map_gen`) and `KSYS_LOCK_MM_READ`.

enum {
    CROSS_X64_SHARED_META_BYTES = 32u * 1024u * 1024u,
    CROSS_X64_SHARED_CODE_BYTES = 32u * 1024u * 1024u,
    CROSS_X64_PRIVATE_JIT_BYTES = 2u * 1024u * 1024u,
    CROSS_X64_ROOT_JIT_BYTES = 16u * 1024u * 1024u,
    CROSS_X64_THREAD_JIT_BYTES = 4u * 1024u * 1024u,
    CROSS_X64_SLICE_SINGLE = 1024u,
    CROSS_X64_SLICE_MULTI = 256u,
};

typedef struct {
    const GuestFileDescription *file;
    uint64_t map_gen;
    uint64_t dev, ino, file_size, mtime_ns, ctime_ns;
} CrossX64FileMemo;

struct CrossX64Thread;

typedef struct CrossX64Process {
    DarwinGuestSpace *space;
    DarwinGuestSpace own_space;
    KernelProcess *process;
    GuestFdTable *files;
    KernelFiles *kernel_files;
    KernelFutexWords futex_words;
    struct CrossX64Thread *first;
    _Atomic uint64_t map_gen;
    _Atomic size_t live_threads;
    int exit_code;
    struct CrossX64Process *next;
} CrossX64Process;

typedef struct {
    KernelVforkChild child;
    uint64_t fs_base;
    uint64_t gs_base;
    uint64_t clear_tid;
} CrossX64InlineVfork;

typedef struct CrossX64Thread {
    DarwinGuestThread dthread;
    CrossX64Process *proc;
    X86CpuState st;
    _Alignas(64) unsigned char xsave[X86_CPU_XSAVE_BYTES];
    void *jit_arena;
    size_t jit_arena_cap;
    IrJit jit;
    int jit_inited;
    CrossX64FileMemo share_memo[4];
    unsigned share_memo_hand;
    uint64_t clear_tid;
    GuestAddress pending_sp;
    GuestAddress pending_entry;
    int exec_pending;
    int exit_code;
    int joinable;
    int heap_allocated;
    _Atomic int started;
    _Atomic int interrupted;
    sigjmp_buf exit_jmp;
    struct CrossX64Thread *next_buried;
} CrossX64Thread;

static struct {
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    int cpu_chosen;
    X86CpuEnv env;
    KernelInprocess *inprocess;
    CrossX64Process root;
    CrossX64Thread root_thread;
    CrossX64Process *processes;
    CrossX64Thread *buried;
    IrJitShare share;
    void *share_meta_buf;
    size_t share_meta_cap;
    void *share_code_buf;
    size_t share_code_cap;
    int share_enabled;
    int cache_read_fd;
    int cache_write_fd;
    int have_build_id;
    IrJitShareBuildId build_id;
    _Atomic int cache_saved;
    int print_stats;
    _Atomic int stats_dumped;
    pthread_mutex_t lock;
    int diagnostic_fd;
    int trace;
} g_x64 = {
    .cache_read_fd = -1,
    .cache_write_fd = -1,
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .diagnostic_fd = STDERR_FILENO,
};

static const GuestIsaPolicy *darwin_x64_isa_policy(void) {
    return g_x64.cpu_chosen ? &g_x64.isa : NULL;
}

static inline CrossX64Thread *cross_x64_thread_of(KernelTask *task) {
    return (CrossX64Thread *)((char *)task - offsetof(CrossX64Thread, dthread.task));
}

static CrossX64Process *cross_x64_process_of(const KernelProcess *process) {
    for (KernelProcess *parent; process && (parent = kernel_vfork_parent(process)); process = parent) {}
    if (process == g_x64.root.process) return &g_x64.root;
    pthread_mutex_lock(&g_x64.lock);
    CrossX64Process *found = NULL;
    for (CrossX64Process *p = g_x64.processes; p; p = p->next) {
        if (p->process == process) {
            found = p;
            break;
        }
    }
    pthread_mutex_unlock(&g_x64.lock);
    return found ? found : &g_x64.root;
}

static void cross_x64_register_proc(CrossX64Process *proc) {
    pthread_mutex_lock(&g_x64.lock);
    proc->next = g_x64.processes;
    g_x64.processes = proc;
    pthread_mutex_unlock(&g_x64.lock);
}

static void cross_x64_unregister_proc(CrossX64Process *proc) {
    pthread_mutex_lock(&g_x64.lock);
    for (CrossX64Process **link = &g_x64.processes; *link; link = &(*link)->next) {
        if (*link == proc) {
            *link = proc->next;
            proc->next = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_x64.lock);
}

static void cross_x64_jit_begin_write(void *ptr, size_t len, void *ctx) {
    (void)ptr;
    (void)len;
    (void)ctx;
    pthread_jit_write_protect_np(0);
}

static void cross_x64_jit_end_write(void *ptr, size_t used, void *ctx) {
    (void)ctx;
    pthread_jit_write_protect_np(1);
    if (used > 0) sys_icache_invalidate(ptr, used);
}

static void cross_x64_exec_invalidate(void *backend, uint64_t start, size_t size) {
    (void)start;
    (void)size;
    CrossX64Process *proc = (CrossX64Process *)backend;
    if (proc) atomic_fetch_add_explicit(&proc->map_gen, 1, memory_order_release);
}

static void cross_x64_exec_noop(void *backend) { (void)backend; }

static const ExecHooks cross_x64_exec_hooks = {
    .invalidate = cross_x64_exec_invalidate,
    .host_block = cross_x64_exec_noop,
    .host_unblock = cross_x64_exec_noop,
};

static void cross_x64_free_thread(CrossX64Thread *t) {
    if (!t) return;
    if (t->jit_inited) {
        ir_jit_destroy(&t->jit);
        t->jit_inited = 0;
    }
    if (t->jit_arena && t->jit_arena != MAP_FAILED) {
        munmap(t->jit_arena, t->jit_arena_cap);
        t->jit_arena = NULL;
    }
    if (t->heap_allocated) free(t);
}

static void cross_x64_reap_buried(void) {
    pthread_mutex_lock(&g_x64.lock);
    CrossX64Thread *list = g_x64.buried;
    g_x64.buried = NULL;
    pthread_mutex_unlock(&g_x64.lock);
    while (list) {
        CrossX64Thread *t = list;
        list = t->next_buried;
        if (!pthread_join(t->dthread.host, NULL)) cross_x64_free_thread(t);
    }
}

static void cross_x64_bury(CrossX64Thread *t) {
    if (!t->joinable) return;
    pthread_mutex_lock(&g_x64.lock);
    t->next_buried = g_x64.buried;
    g_x64.buried = t;
    pthread_mutex_unlock(&g_x64.lock);
}

static int cross_x64_share_key(void *ctx, uint64_t pc, size_t len, IrJitShareKey *out_key) {
    CrossX64Thread *t = (CrossX64Thread *)ctx;
    if (!t || !t->proc || !t->proc->space || !out_key) return 0;
    const GuestMemory *mem = &t->proc->space->memory;
    size_t span = len ? len : 1u;
    if (span > UINT64_MAX - pc) return 0;
    size_t idx = 0;
    if (!mm_find_region(mem, pc, &idx)) return 0;
    const GuestRegion *r = guest_region_at(mem, idx);
    if (pc < r->start.value || span > r->size - (pc - r->start.value)) return 0;
    if ((r->permissions & (GUEST_EXEC | GUEST_WRITE | GUEST_SHARED | GUEST_ANONYMOUS)) != GUEST_EXEC)
        return 0;
    if (!r->mapping.file) return 0;

    uint64_t cur_gen = atomic_load_explicit(&t->proc->map_gen, memory_order_acquire);
    const CrossX64FileMemo *hit = NULL;
    for (unsigned i = 0; i < 4u; ++i) {
        if (t->share_memo[i].file == r->mapping.file && t->share_memo[i].map_gen == cur_gen) {
            hit = &t->share_memo[i];
            break;
        }
    }
    CrossX64FileMemo fresh;
    if (!hit) {
        const GuestFdResource *res = guest_file_resource(r->mapping.file);
        KernelStat st = {0};
        if (!res || !res->ops || !res->ops->stat || res->ops->stat(res->metadata, &st) != 0) return 0;
        fresh = (CrossX64FileMemo){
            .file = r->mapping.file,
            .map_gen = cur_gen,
            .dev = st.dev ? st.dev : r->mapping.dev,
            .ino = st.ino ? st.ino : r->mapping.ino,
            .file_size = (uint64_t)st.size,
            .mtime_ns = (uint64_t)st.mtime.sec * UINT64_C(1000000000) + (uint64_t)st.mtime.nsec,
            .ctime_ns = (uint64_t)st.ctime.sec * UINT64_C(1000000000) + (uint64_t)st.ctime.nsec,
        };
        unsigned slot = (t->share_memo_hand++) & 3u;
        t->share_memo[slot] = fresh;
        hit = &t->share_memo[slot];
    }

    *out_key = (IrJitShareKey){
        .dev = hit->dev,
        .ino = hit->ino,
        .file_size = hit->file_size,
        .mtime_ns = hit->mtime_ns,
        .ctime_ns = hit->ctime_ns,
        .file_offset = r->mapping.offset + (pc - r->start.value),
        .pc = pc,
        .flavor = ((uint64_t)GUEST_X86_64 << 32) | (uint64_t)(uint32_t)g_x64.cpu.baseline,
    };
    return 1;
}

static int cross_x64_fd_write(void *ctx, const void *src, size_t len) {
    int fd = *(const int *)ctx;
    const uint8_t *p = (const uint8_t *)src;
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

void cross_x86_64_darwin_take_cache_fds(int read_fd, int write_fd) {
    if (read_fd >= 0 && fcntl(read_fd, F_GETFD) >= 0) {
        g_x64.cache_read_fd = fcntl(read_fd, F_DUPFD_CLOEXEC, 64);
        (void)close(read_fd);
    }
    if (write_fd >= 0 && fcntl(write_fd, F_GETFD) >= 0) {
        if (pread(write_fd, &g_x64.build_id, sizeof(g_x64.build_id), 0) == (ssize_t)sizeof(g_x64.build_id)) {
            g_x64.have_build_id = 1;
        }
        g_x64.cache_write_fd = fcntl(write_fd, F_DUPFD_CLOEXEC, 64);
        (void)close(write_fd);
    }
}

static void cross_x64_save_cache(void) {
    if (atomic_exchange_explicit(&g_x64.cache_saved, 1, memory_order_acq_rel) != 0) return;
    int wfd = g_x64.cache_write_fd;
    g_x64.cache_write_fd = -1;
    if (wfd < 0) return;
    int saved_ok = 0;
    if (g_x64.share_enabled && g_x64.have_build_id && !debug_option("no-translation-cache")) {
        uint64_t pub = 0;
        ir_jit_share_stats(&g_x64.share, &pub, NULL, NULL, NULL);
        // Within the directory's largest budget, or the fixed one: over it the save leaves out the
        // least used blocks (arch/ir/ir_jit_share.h); the directory's owner holds it to its own.
        const char *lim_opt = debug_option("translation-cache-limit");
        uint64_t limit = lim_opt ? strtoull(lim_opt, NULL, 0) : CACHE_BUDGET_MOST;
        if (pub >= 8u || (pub > 0 && ir_jit_share_file_blocks(&g_x64.share) == 0)) {
            if (ftruncate(wfd, 0) == 0 && lseek(wfd, 0, SEEK_SET) == 0 &&
                ir_jit_share_save(&g_x64.share, &g_x64.build_id, limit, cross_x64_fd_write, &wfd, NULL) == 0) {
                saved_ok = 1;
            }
        }
    }
    if (!saved_ok) (void)ftruncate(wfd, 0);
    (void)close(wfd);
}

static void cross_x64_dump_stats(void) {
    cross_x64_save_cache();
    if (!g_x64.print_stats) return;
    if (atomic_exchange_explicit(&g_x64.stats_dumped, 1, memory_order_acq_rel) != 0) return;
    uint64_t pub = 0, hits = 0, loaded = 0;
    size_t mused = 0, cused = 0;
    if (g_x64.share_enabled) {
        ir_jit_share_stats(&g_x64.share, &pub, &hits, &mused, &cused);
        loaded = ir_jit_share_loaded_count(&g_x64.share);
    }
    dprintf(g_x64.diagnostic_fd,
            "[ir-jit-share] enabled=%d published=%llu hits=%llu meta_used=%zu code_used=%zu loaded=%llu\n",
            g_x64.share_enabled, (unsigned long long)pub, (unsigned long long)hits,
            mused, cused, (unsigned long long)loaded);
}

static int cross_x64_ensure_jit(CrossX64Thread *t, size_t arena_bytes) {
    if (t->jit_inited) return 0;
    if (g_x64.share_enabled && arena_bytes > CROSS_X64_PRIVATE_JIT_BYTES)
        arena_bytes = CROSS_X64_PRIVATE_JIT_BYTES;
    void *arena = mmap(NULL, arena_bytes, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
    if (arena == MAP_FAILED) return -1;
    IrJitExecOps ops = {
        .ctx = NULL,
        .begin_write = cross_x64_jit_begin_write,
        .end_write = cross_x64_jit_end_write,
    };
    if (ir_jit_init(&t->jit, ir_a64_emit_jit, (uint8_t *)arena, arena_bytes, &ops, 12) != 0) {
        munmap(arena, arena_bytes);
        return -1;
    }
    t->jit_arena = arena;
    t->jit_arena_cap = arena_bytes;
    t->jit_inited = 1;
    ir_jit_enable_fast(&t->jit, &t->proc->space->memory, guest_page_host);
    ir_jit_set_extent_host(&t->jit, guest_extent_host);
    if (g_x64.share_enabled)
        ir_jit_attach_share(&t->jit, &g_x64.share, cross_x64_share_key, t);
    return 0;
}

static void cross_x64_interrupt_signal(void *context) {
    (void)context;
    DarwinGuestThread *cur = darwin_guest_thread_current();
    if (!cur) return;
    CrossX64Thread *t = cross_x64_thread_of(&cur->task);
    atomic_store_explicit(&t->interrupted, 1, memory_order_release);
}

static const DarwinSignalEngine cross_x64_signal_engine = {
    .interrupt = cross_x64_interrupt_signal,
};

// ---- KernelThreadHost (core/task/guest_thread.h) ------------------------------------------------

static void __attribute__((noreturn)) cross_x64_thread_exit(KernelTask *task, int status) {
    CrossX64Thread *t = cross_x64_thread_of(task);
    t->exit_code = status & 0xff;
    siglongjmp(t->exit_jmp, 1);
}

static void __attribute__((noreturn)) cross_x64_process_exit(KernelTask *task, int status) {
    (void)task;
    int code = status & 0xff;
    cross_x64_dump_stats();
    darwin_guest_on_exit(code);
    _exit(code);
}

static void __attribute__((noreturn)) cross_x64_process_dies(KernelTask *task, int signal) {
    (void)task;
    int code = 128 + (signal & 0x7f);
    cross_x64_dump_stats();
    darwin_guest_on_exit(code);
    _exit(code);
}

static int64_t cross_x64_finish_vfork(CrossX64Thread *t, GuestContext *regs, int64_t host, int32_t status) {
    KernelTask *task = &t->dthread.task;
    KernelVforkChild *child = kernel_vfork_child(task->process);
    CrossX64InlineVfork *save = (CrossX64InlineVfork *)child;
    int64_t result = host;
    task->regs = regs;
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    if (!host) kernel_vfork_exit(task, status);
    kernel_vfork_join(task, &result);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    t->st.fs_base = save->fs_base;
    t->st.gs_base = save->gs_base;
    t->clear_tid = save->clear_tid;
    if (kernel_vfork_release(child)) free(save);
    atomic_fetch_add_explicit(&t->proc->map_gen, 1, memory_order_release);
    return kernel_ptable_pid_visible(kernel_process_table(task->process), task->process->pid, (int32_t)result);
}

static int64_t cross_x64_vfork_end(KernelTask *task, int32_t status) {
    return cross_x64_finish_vfork(cross_x64_thread_of(task), task->regs, 0, status);
}

static const KernelThreadHost cross_x64_thread_host = {
    .inprocess = &g_x64.inprocess,
    .thread_exit = cross_x64_thread_exit,
    .process_exit = cross_x64_process_exit,
    .process_dies = cross_x64_process_dies,
    .vfork_end = cross_x64_vfork_end,
};

static void cross_x64_finish_thread(CrossX64Thread *t) {
    CrossX64Process *proc = t->proc;
    KernelTask *task = &t->dthread.task;

    if (t->clear_tid) {
        GuestAddress address = {.value = t->clear_tid};
        kernel_rwlock_read_lock(&proc->process->locks.mm);
        int wrote = 0;
        if (!(t->clear_tid & 3) &&
            guest_memory_piece_prefix(&proc->space->memory, address, sizeof(uint32_t), GUEST_WRITE) == sizeof(uint32_t)) {
            _Atomic uint32_t *word = (_Atomic uint32_t *)guest_memory_data(&proc->space->memory, t->clear_tid);
            if (word) {
                atomic_store_explicit(word, 0, memory_order_release);
                wrote = 1;
            }
        } else {
            uint32_t zero = 0;
            wrote = guest_copy_out(&proc->space->memory, t->clear_tid, &zero, sizeof(zero)) == 0;
        }
        if (wrote)
            kernel_futex_wake_word(darwin_guest_futex_table(proc->process), &proc->space->memory, t->clear_tid, 1);
        kernel_rwlock_read_unlock(&proc->process->locks.mm);
    }

    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    kernel_task_exit(task);
    darwin_guest_thread_detach(&t->dthread);
    size_t remaining = atomic_fetch_sub_explicit(&proc->live_threads, 1, memory_order_acq_rel) - 1;
    kernel_lock_release(task);

    if (remaining == 0) {
        int32_t status = kernel_process_ending(proc->process);
        int signal = status & 0x7f;
        proc->exit_code = status < 0 ? t->exit_code : signal ? 128 + signal : (status >> 8) & 0xff;
        if (g_x64.inprocess && kernel_inprocess_ends_alone(g_x64.inprocess, proc->process)) {
            KernelInprocessChild child = {
                .process = proc->process,
                .task = &proc->first->dthread.task,
                .files = proc->files,
                .kernel_files = proc->kernel_files,
                .host = proc,
            };
            // If a non-first thread is the last survivor, bury `t` as well; `proc->first` is buried
            // inside `inprocess_process_release` after `darwin_guest_process_free`.
            int is_first = (t == proc->first);
            kernel_inprocess_end(g_x64.inprocess, &child, proc->exit_code);
            if (!is_first) cross_x64_bury(t);
            return;
        }
        if (proc->process == darwin_guest_process()) darwin_guest_on_exit(proc->exit_code);
        _exit(proc->exit_code);
    }

    if (t != proc->first) cross_x64_bury(t);
}

static void cross_x64_run_loop(CrossX64Thread *t) {
    CrossX64Process *proc = t->proc;
    KernelTask *task = &t->dthread.task;
    GuestMemory *memory = &proc->space->memory;

    IrMemory ir_mem = {
        .ctx = memory,
        .delta = 0,
        .limit = 0,
        .read = guest_ir_read,
        .write = guest_ir_write,
        .paged = NULL,
    };
    IrCacheHost host = {
        .ctx = memory,
        .guest = &x86_ir_guest,
        .read_code = guest_read_code,
        .same_code = NULL,
        .lift = guest_lift_x64,
        .generation = &proc->map_gen,
        .writable = guest_code_writable,
        .owner = (uint64_t)(uintptr_t)t,
    };

    for (;;) {
        if (atomic_load_explicit(&t->interrupted, memory_order_acquire) ||
            task->exiting ||
            atomic_load_explicit(&proc->process->freezing, memory_order_acquire) ||
            kernel_signal_deliverable(task)) {
            atomic_store_explicit(&t->interrupted, 0, memory_order_relaxed);
            GuestContext regs;
            save_x64_context(&t->st, &g_x64.cpu, t->xsave, &regs);
            kernel_thread_safe_point(&cross_x64_thread_host, task, &regs, NULL);
            x86_cpu_state_load(&t->st, &regs);
        }

        uint64_t budget = atomic_load_explicit(&proc->live_threads, memory_order_relaxed) > 1
                              ? CROSS_X64_SLICE_MULTI
                              : CROSS_X64_SLICE_SINGLE;
        IrExit ex;
        uint64_t ran = 0;
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int rc = ir_jit_run(&t->jit, &host, &t->st, &ir_mem, budget, &ran, &ex);
        kernel_lock_release(task);

        if (rc != 0) {
            dprintf(g_x64.diagnostic_fd, "vmia: x86-64 IR JIT execution failed at rip=%#llx\n",
                    (unsigned long long)t->st.rip);
            cross_x64_thread_exit(task, 125);
        }
        if (ex.kind == IR_EXIT_JUMP) continue;

        if (ex.kind == IR_EXIT_SYSCALL) {
            uint64_t nr = t->st.gpr[X86_RAX];
            GuestContext regs;
            save_x64_context(&t->st, &g_x64.cpu, t->xsave, &regs);
            GuestSyscall call = {
                .number = nr,
                .args = {t->st.gpr[X86_RDI], t->st.gpr[X86_RSI], t->st.gpr[X86_RDX],
                         t->st.gpr[10], t->st.gpr[8], t->st.gpr[9]},
                .regs = &regs,
            };
            task->regs = &regs;
            GuestSyscallResult result = linux_x86_64_syscall(task, &call);
            if ((nr == 59 || nr == 322) && result.value > 0 && kernel_vfork_active(task->process)) {
                kernel_lock_widen(task, KSYS_LOCK_ALL);
                result.value = cross_x64_finish_vfork(t, &regs, result.value, 0);
            }
            if (nr == 11 && result.value == 0 && !result.seccomp_blocked && !result.exited &&
                x86_unmap_exits_thread(task->process->memory, &call)) {
                result.exited = GUEST_EXIT_THREAD;
            }
            kernel_thread_syscall_end(&cross_x64_thread_host, task, &call, result);
            x86_cpu_state_load(&t->st, &regs);
            continue;
        }

        if (ex.kind == IR_EXIT_FAULT || ex.kind == IR_EXIT_TRAP) {
            x86_cpu_exit(&t->st, &ex);
            if (x86_cpu_fetch_faulted(&t->st))
                x86_cpu_fetch_fault(&t->st, guest_memory_access_at(memory, t->st.exit_info[2]));
            int sig = (int)t->st.exit_info[0];
            GuestContext regs;
            save_x64_context(&t->st, &g_x64.cpu, t->xsave, &regs);
            regs.trapno = t->st.exit_info[3] & 0xffffffffu;
            regs.error = t->st.exit_info[3] >> 32;
            regs.cr2 = (sig == 11 || sig == 7) ? t->st.exit_info[2] : 0;
            KernelGuestFault fault = {
                .signal = sig > 0 ? sig : 11,
                .code = (int32_t)t->st.exit_info[1],
                .address = t->st.exit_info[2],
                .precise = sig > 0,
            };
            if (g_x64.trace) {
                dprintf(g_x64.diagnostic_fd,
                        "vmia ir-jit fault pid=%d tid=%d sig=%d code=%d rip=%#llx addr=%#llx\n",
                        proc->process->pid, t->dthread.tid, fault.signal, fault.code,
                        (unsigned long long)ex.pc, (unsigned long long)fault.address);
            }
            kernel_thread_safe_point(&cross_x64_thread_host, task, &regs, &fault);
            x86_cpu_state_load(&t->st, &regs);
            continue;
        }

        dprintf(g_x64.diagnostic_fd,
                "vmia: x86-64 guest stopped (kind=%u trap=%u fault=%u rip=%#llx addr=%#llx)\n",
                ex.kind, ex.trap, ex.fault, (unsigned long long)ex.pc, (unsigned long long)ex.info);
        cross_x64_thread_exit(task, 125);
    }
}

static void *cross_x64_pthread_main(void *arg) {
    CrossX64Thread *t = (CrossX64Thread *)arg;
    while (!atomic_load_explicit(&t->started, memory_order_acquire)) sched_yield();

    if (sigsetjmp(t->exit_jmp, 0) != 0) {
        cross_x64_finish_thread(t);
        return NULL;
    }

    darwin_guest_thread_enter(&t->dthread);
    KernelTask *task = &t->dthread.task;
    kernel_current = task;

    // Wait for creator's clone_thread / inprocess start() to finish releasing KSYS_LOCK_ALL.
    kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
    if (t->exec_pending) {
        t->exec_pending = 0;
        x86_cpu_state_init(&t->st, &g_x64.env);
        t->st.rip = t->pending_entry.value;
        t->st.gpr[X86_RSP] = t->pending_sp.value;
        t->st.fs_base = 0;
        t->st.gs_base = 0;
        t->clear_tid = 0;
        memset(t->xsave, 0, sizeof(t->xsave));
    }
    kernel_lock_release(task);

    if (cross_x64_ensure_jit(t, CROSS_X64_THREAD_JIT_BYTES) != 0) {
        dprintf(g_x64.diagnostic_fd, "vmia: cannot allocate per-thread MAP_JIT arena\n");
        cross_x64_thread_exit(task, 125);
    }

    cross_x64_run_loop(t);
    return NULL;
}

// ---- HostTask & DarwinGuestEngine ---------------------------------------------------------------

static int64_t cross_x64_clone_thread(KernelTask *parent_task, const uint64_t args[6]) {
    cross_x64_reap_buried();
    CrossX64Thread *parent = cross_x64_thread_of(parent_task);
    CrossX64Process *proc = parent->proc;
    uint64_t flags = args[0];
    uint64_t stack = args[1];
    uint64_t child_tid = args[3];
    uint64_t tls = args[4];
    int32_t tid = (int32_t)args[5];

    CrossX64Thread *child = NULL;
    if (posix_memalign((void **)&child, 64, sizeof(*child)) != 0 || !child) return -LINUX_ENOMEM;
    memset(child, 0, sizeof(*child));
    child->proc = proc;
    child->heap_allocated = 1;
    child->st = parent->st;
    memcpy(child->xsave, parent->xsave, sizeof(child->xsave));
    if (parent_task->regs) {
        x86_cpu_state_load(&child->st, parent_task->regs);
        if (parent_task->regs->xsave && parent_task->regs->xsave_size <= sizeof(child->xsave))
            memcpy(child->xsave, parent_task->regs->xsave, parent_task->regs->xsave_size);
    }
    child->st.gpr[X86_RAX] = 0;
    if (stack) child->st.gpr[X86_RSP] = stack;
    if (flags & KERNEL_CLONE_SETTLS) child->st.fs_base = tls;
    if (flags & KERNEL_CLONE_CHILD_CLEARTID) child->clear_tid = child_tid;

    kernel_task_clone(&child->dthread.task, parent_task, 1);
    int files_err = kernel_task_clone_files(&child->dthread.task, parent_task, flags);
    if (files_err) {
        kernel_task_release(&child->dthread.task);
        free(child);
        return files_err;
    }
    child->dthread.tid = tid;

    pthread_t host_thr;
    int err = darwin_guest_create_host_thread(&host_thr, cross_x64_pthread_main, child);
    if (err) {
        kernel_task_release(&child->dthread.task);
        free(child);
        return -darwin_linux_errno(err);
    }
    child->joinable = 1;
    darwin_guest_thread_attach(&child->dthread, host_thr);
    atomic_fetch_add_explicit(&proc->live_threads, 1, memory_order_acq_rel);
    atomic_store_explicit(&child->started, 1, memory_order_release);
    return tid;
}

static int64_t cross_x64_set_tid_address(KernelTask *task, uint64_t address) {
    cross_x64_thread_of(task)->clear_tid = address;
    return 0;
}

static int64_t cross_x64_arch_prctl(KernelTask *task, uint64_t code, uint64_t address) {
    CrossX64Thread *t = cross_x64_thread_of(task);
    const GuestMemory *memory = task->process->memory;
    uint64_t task_size = task->process->abi->task_size;
    switch (code) {
    case X86_ARCH_SET_FS:
        if (address >= task_size) return -LINUX_EPERM;
        t->st.fs_base = address;
        return 0;
    case X86_ARCH_SET_GS:
        if (address >= task_size) return -LINUX_EPERM;
        t->st.gs_base = address;
        return 0;
    case X86_ARCH_GET_FS:
        return guest_copy_out(memory, address, &t->st.fs_base, sizeof(uint64_t)) ? -LINUX_EFAULT : 0;
    case X86_ARCH_GET_GS:
        return guest_copy_out(memory, address, &t->st.gs_base, sizeof(uint64_t)) ? -LINUX_EFAULT : 0;
    default:
        return -LINUX_EINVAL;
    }
}

static void cross_x64_thread_bases(KernelTask *task, int set, uint64_t bases[2]) {
    CrossX64Thread *t = cross_x64_thread_of(task);
    if (set) {
        t->st.fs_base = bases[0];
        t->st.gs_base = bases[1];
    } else {
        bases[0] = t->st.fs_base;
        bases[1] = t->st.gs_base;
    }
}

static int64_t cross_x64_start_vfork(KernelTask *task, const uint64_t args[6]) {
    CrossX64Thread *t = cross_x64_thread_of(task);
    uint64_t flags = args[0];
    uint64_t stack = args[1];
    uint64_t child_tid = args[3];
    uint64_t tls = args[4];
    if (!task->regs) return -LINUX_ENOSYS;
    if (stack && ((stack & 7) || stack < 16 ||
                  guest_memory_prefix(task->process->memory, (GuestAddress){stack - 16}, 16, GUEST_WRITE) != 16))
        return -LINUX_EFAULT;

    CrossX64InlineVfork *vf = calloc(1, sizeof(*vf));
    if (!vf) return -LINUX_ENOMEM;
    vf->fs_base = t->st.fs_base;
    vf->gs_base = t->st.gs_base;
    vf->clear_tid = t->clear_tid;

    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    int error = kernel_vfork_start(task, &vf->child, flags, vf);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) {
        free(vf);
        return error;
    }
    if (flags & KERNEL_CLONE_SETTLS) t->st.fs_base = tls;
    t->clear_tid = (flags & KERNEL_CLONE_CHILD_CLEARTID) ? child_tid : 0;
    if (stack) task->process->abi->set_stack_pointer(task->regs, stack);
    return 0;
}

static int64_t cross_x64_fork(KernelTask *task, const uint64_t args[6]) {
    if (args[0] & KERNEL_CLONE_VM) return cross_x64_start_vfork(task, args);
    return darwin_guest_fork(task, args);
}

static const HostTask cross_x64_host_task = {
    .clone_thread = cross_x64_clone_thread,
    .fork = cross_x64_fork,
    .execve = darwin_guest_execve,
    .futex = darwin_guest_futex,
    .set_tid_address = cross_x64_set_tid_address,
    .arch_prctl = cross_x64_arch_prctl,
    .thread_bases = cross_x64_thread_bases,
    .prlimit = darwin_guest_prlimit,
    .usage = darwin_guest_usage,
    .clone_fs_vfork = 1,
};

static const char *cross_x64_check_program(const KernelProgram *program) {
    if (program->image.interpreter && (program->interpreter.fixed || program->interpreter.interpreter))
        return "dynamic ELF requires an ET_DYN interpreter without PT_INTERP";
    return NULL;
}

static int cross_x64_replace_program(KernelProgram *program) {
    CrossX64Process *proc = cross_x64_process_of(kernel_current->process);
    DarwinGuestSpace *space = proc->space;
    if (!space) return -LINUX_ENOMEM;

    MmSpace mm = darwin_space_mm(space);
    GuestMemory *mem = &space->memory;
    if (mem->stack.size) {
        mm.host->unmap(&mm, mem->stack.start.value, mem->stack.size);
        mem->stack = (GuestRegion){0};
    }
    mm_reset(&mm);
    kernel_objects_forget(mem);
    guest_regions_dispose(mem);
    darwin_space_reset(space);
    space->next = space->top;

    GuestAddress sp = {0}, entry = {0};
    KernelImageFile program_file = kernel_program_image(program);
    KernelImageFile interpreter_file = kernel_program_interpreter_image(program);
    const char *error = fixed_native_install(space, proc->process, &program->image, &program_file,
                                             &program->interpreter,
                                             program->interpreter_contents.data ? &interpreter_file : NULL,
                                             program->exec.path, program->exec.argc, program->exec.argv,
                                             program->exec.envc, program->exec.envp, &sp, &entry);
    if (error) {
        dprintf(g_x64.diagnostic_fd, "vmia ir-jit execve: %s\n", error);
        return -LINUX_ENOMEM;
    }

    atomic_fetch_add_explicit(&proc->map_gen, 1, memory_order_release);
    CrossX64Thread *t = cross_x64_thread_of(kernel_current);
    // Non-leader thread calling execve becomes the new thread-group leader (`task->tid == pid`).
    t->dthread.tid = proc->process->pid;
    memset(t->share_memo, 0, sizeof(t->share_memo));
    if (t->jit_inited) ir_jit_flush(&t->jit);
    x86_cpu_state_init(&t->st, &g_x64.env);
    t->st.rip = entry.value;
    t->st.gpr[X86_RSP] = sp.value;
    t->st.fs_base = 0;
    t->st.gs_base = 0;
    t->clear_tid = 0;
    memset(t->xsave, 0, sizeof(t->xsave));
    if (kernel_current->regs) save_x64_context(&t->st, &g_x64.cpu, t->xsave, kernel_current->regs);
    return 0;
}

const DarwinGuestEngine cross_x86_64_darwin_guest_engine = {
    .machine = GUEST_X86_64,
    .abi = &guest_abi_x86_64,
    .check = cross_x64_check_program,
    .replace = cross_x64_replace_program,
    .task = &cross_x64_host_task,
};

// ---- KernelInprocessOps (in-process fork / vfork+execve over 4 KiB DARWIN_SPACE_SUBPAGES) -------

static int cross_x64_inprocess_process_new(void *ctx, KernelTask *creator, KernelInprocessChild *out) {
    (void)ctx;
    cross_x64_reap_buried();
    CrossX64Process *parent = cross_x64_process_of(creator->process);
    CrossX64Process *self = calloc(1, sizeof(*self));
    if (!self) return -LINUX_ENOMEM;
    self->space = &self->own_space;
    atomic_init(&self->map_gen, 1);

    int err = darwin_space_init_like(self->space, parent->space);
    if (err) {
        free(self);
        return err;
    }
    err = darwin_guest_process_new(creator->process, &self->space->memory, self->space, &self->process,
                                   &self->files, &self->kernel_files);
    if (err) {
        darwin_space_destroy(self->space);
        free(self);
        return err;
    }
    exec_hooks_set(&self->space->memory, &cross_x64_exec_hooks, self);
    kernel_futex_table_words(&self->futex_words, darwin_guest_futex_table(self->process), &kernel_block_hooks, 0);
    self->process->futex_words = &self->futex_words;
    (void)kernel_signal_set_cpu(self->process, &g_x64.cpu);

    CrossX64Thread *first = NULL;
    if (posix_memalign((void **)&first, 64, sizeof(*first)) != 0 || !first) {
        darwin_guest_process_free(self->process);
        darwin_space_destroy(self->space);
        free(self);
        return -LINUX_ENOMEM;
    }
    memset(first, 0, sizeof(*first));
    first->proc = self;
    first->heap_allocated = 1;
    first->dthread.task.process = self->process;
    x86_cpu_state_init(&first->st, &g_x64.env);
    self->first = first;
    atomic_init(&self->live_threads, 1);
    cross_x64_register_proc(self);

    *out = (KernelInprocessChild){
        .process = self->process,
        .task = &first->dthread.task,
        .files = self->files,
        .kernel_files = self->kernel_files,
        .host = self,
    };
    return 0;
}

static MmSpace cross_x64_inprocess_space(void *ctx, KernelProcess *process) {
    (void)ctx;
    return darwin_space_mm(cross_x64_process_of(process)->space);
}

static void cross_x64_inprocess_space_forked(void *ctx, KernelInprocessChild *child, KernelProcess *parent) {
    (void)ctx;
    CrossX64Process *self = child->host;
    darwin_space_forked(self->space, cross_x64_process_of(parent)->space);
    darwin_guest_process_forked(child->process, parent);
}

static int cross_x64_inprocess_thread_fork(void *ctx, KernelTask *parent_task, KernelInprocessChild *child,
                                           const KernelCloneArgs *request) {
    (void)ctx;
    CrossX64Thread *from = cross_x64_thread_of(parent_task);
    CrossX64Process *self = child->host;
    CrossX64Thread *first = self->first;
    first->st = from->st;
    memcpy(first->xsave, from->xsave, sizeof(first->xsave));
    if (parent_task->regs) {
        x86_cpu_state_load(&first->st, parent_task->regs);
        if (parent_task->regs->xsave && parent_task->regs->xsave_size <= sizeof(first->xsave))
            memcpy(first->xsave, parent_task->regs->xsave, parent_task->regs->xsave_size);
    }
    first->st.gpr[X86_RAX] = 0; // fork returns 0 in child
    if (request->stack) first->st.gpr[X86_RSP] = request->stack;
    if (request->flags & KERNEL_CLONE_SETTLS) first->st.fs_base = request->tls;
    first->clear_tid = (request->flags & KERNEL_CLONE_CHILD_CLEARTID) ? request->child_tid : 0;
    return 0;
}

static int cross_x64_inprocess_load(void *ctx, KernelInprocessChild *child, void *program_ptr) {
    (void)ctx;
    CrossX64Process *self = child->host;
    KernelProgram *program = program_ptr;
    GuestAddress sp = {0}, entry = {0};
    KernelImageFile program_file = kernel_program_image(program);
    KernelImageFile interpreter_file = kernel_program_interpreter_image(program);
    const char *error = fixed_native_install(self->space, self->process, &program->image, &program_file,
                                             &program->interpreter,
                                             program->interpreter_contents.data ? &interpreter_file : NULL,
                                             program->exec.path, program->exec.argc, program->exec.argv,
                                             program->exec.envc, program->exec.envp, &sp, &entry);
    kernel_program_release(program);
    *program = (KernelProgram){0};
    if (error) {
        if (g_x64.trace) dprintf(g_x64.diagnostic_fd, "vmia ir-jit inprocess exec: %s\n", error);
        return -LINUX_ENOMEM;
    }
    self->first->pending_sp = sp;
    self->first->pending_entry = entry;
    self->first->exec_pending = 1;
    return 0;
}

static int64_t cross_x64_inprocess_thread_start(void *ctx, KernelInprocessChild *child, int at_program) {
    (void)ctx;
    CrossX64Process *self = child->host;
    CrossX64Thread *first = self->first;
    if (!at_program) first->exec_pending = 0;
    first->dthread.tid = child->task->tid;

    pthread_t host_thr;
    int err = darwin_guest_create_host_thread(&host_thr, cross_x64_pthread_main, first);
    if (err) return -darwin_linux_errno(err);
    first->joinable = 1;
    darwin_guest_thread_attach(&first->dthread, host_thr);
    atomic_store_explicit(&first->started, 1, memory_order_release);
    return child->task->tid;
}

static void cross_x64_inprocess_process_release(void *ctx, KernelInprocessChild *child) {
    (void)ctx;
    CrossX64Process *self = child->host;
    if (!self) return;
    cross_x64_unregister_proc(self);
    CrossX64Thread *first = self->first;
    self->first = NULL;
    if (self->process) darwin_guest_process_free(self->process);
    darwin_space_destroy(self->space);
    free(self);
    if (first) {
        if (first->joinable) cross_x64_bury(first);
        else cross_x64_free_thread(first);
    }
}

static const KernelInprocessOps cross_x64_inprocess_ops = {
    .process_new = cross_x64_inprocess_process_new,
    .space = cross_x64_inprocess_space,
    .space_forked = cross_x64_inprocess_space_forked,
    .thread_fork = cross_x64_inprocess_thread_fork,
    .load = cross_x64_inprocess_load,
    .thread_start = cross_x64_inprocess_thread_start,
    .process_release = cross_x64_inprocess_process_release,
};

const char *cross_x86_64_darwin_choose_cpu(const char *cpu_name) {
    int baseline = GUEST_CPU_X86_64_V3_CRYPTO;
    if (cpu_name && *cpu_name && strcmp(cpu_name, "host") != 0) {
        baseline = guest_cpu_baseline_parse(GUEST_X86_64, cpu_name);
        if (baseline < 0) return "--cpu names no x86-64 CPU baseline";
    }
    GuestCpuModel executes;
    if (guest_cpu_model_init(&executes, GUEST_X86_64, GUEST_CPU_X86_64_V3_CRYPTO, NULL, NULL))
        return "cannot initialize x86-64 IR JIT execution model";
    const char *cpu_err = guest_cpu_model_init(&g_x64.cpu, GUEST_X86_64, (GuestCpuBaseline)baseline, NULL, NULL);
    if (cpu_err) return cpu_err;
    if (guest_cpu_model_check(&g_x64.cpu, &executes, NULL, NULL))
        return "the x86-64 IR JIT runs a named baseline up to x86-64-v3-crypto";
    guest_isa_policy_init(&g_x64.isa, &g_x64.cpu, &executes, &x86_isa_translator);
    g_x64.env = (X86CpuEnv){
        .cpu = &g_x64.cpu,
        .host_cpuid = NULL,
        .tsc = host_tsc,
        .ctx = NULL,
    };
    g_x64.cpu_chosen = 1;
    darwin_guest_show_cpu(&g_x64.cpu);
    return NULL;
}

void cross_x86_64_darwin_start_inprocess(KernelInprocess *inprocess) {
    g_x64.inprocess = inprocess;
    kernel_inprocess_init(inprocess, darwin_guest_process(), &cross_x64_inprocess_ops, NULL, getpid());
    darwin_guest_set_inprocess(inprocess);
}

int cross_x86_64_darwin_run(DarwinGuestSpace *space, GuestAddress sp, GuestAddress entry,
                            const char *cpu_name, int diagnostic_fd, int trace) {
    g_x64.diagnostic_fd = diagnostic_fd >= 0 ? diagnostic_fd : STDERR_FILENO;
    g_x64.trace = trace;
    g_x64.print_stats = debug_option("shadow-stats") != NULL;

    const char *share_opt = debug_option("shadow-share");
    int want_share = !(share_opt && strcmp(share_opt, "off") == 0);
    if (want_share && !g_x64.share_enabled) {
        void *mbuf = mmap(NULL, CROSS_X64_SHARED_META_BYTES, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        void *cbuf = mmap(NULL, CROSS_X64_SHARED_CODE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
        if (mbuf != MAP_FAILED && cbuf != MAP_FAILED) {
            IrJitShareExecOps sops = {
                .ctx = NULL,
                .begin_write = cross_x64_jit_begin_write,
                .end_write = cross_x64_jit_end_write,
            };
            if (ir_jit_share_init(&g_x64.share, (uint8_t *)mbuf, CROSS_X64_SHARED_META_BYTES,
                                  (uint8_t *)cbuf, CROSS_X64_SHARED_CODE_BYTES, &sops) == 0) {
                ir_jit_share_set_reloc_emitter(&g_x64.share, ir_a64_emit_jit_reloc, 0);
                g_x64.share_meta_buf = mbuf;
                g_x64.share_meta_cap = CROSS_X64_SHARED_META_BYTES;
                g_x64.share_code_buf = cbuf;
                g_x64.share_code_cap = CROSS_X64_SHARED_CODE_BYTES;
                g_x64.share_enabled = 1;
            }
        }
        if (!g_x64.share_enabled) {
            if (mbuf != MAP_FAILED) munmap(mbuf, CROSS_X64_SHARED_META_BYTES);
            if (cbuf != MAP_FAILED) munmap(cbuf, CROSS_X64_SHARED_CODE_BYTES);
        }
    }
    if (g_x64.cache_read_fd >= 0) {
        int rfd = g_x64.cache_read_fd;
        g_x64.cache_read_fd = -1;
        if (g_x64.share_enabled && g_x64.have_build_id && !debug_option("no-translation-cache")) {
            // Read whole, and kept for as long as the pool is used: a block is copied from it when
            // it is first wanted (arch/ir/ir_jit_share.h, ir_jit_share_attach). Not mapped: this
            // worker's file is written again in place when the process ends (cross_x64_save_cache),
            // while the save still reads the blocks it keeps from here.
            const IrGuest *const guests[] = {&x86_ir_guest};
            struct stat status;
            uint8_t *image = NULL;
            size_t bytes = 0;
            if (!fstat(rfd, &status) && status.st_size > 0 && (uint64_t)status.st_size <= CACHE_BUDGET_MOST)
                image = malloc((size_t)status.st_size);
            while (image && bytes < (size_t)status.st_size) {
                ssize_t n = pread(rfd, image + bytes, (size_t)status.st_size - bytes, (off_t)bytes);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                bytes += (size_t)n;
            }
            if (image && (bytes != (size_t)status.st_size ||
                          ir_jit_share_attach(&g_x64.share, guests, 1, &g_x64.build_id, image, bytes) != 0))
                free(image);
        }
        (void)close(rfd);
    }

    if (!g_x64.cpu_chosen) {
        const char *cpu_err = cross_x86_64_darwin_choose_cpu(cpu_name);
        if (cpu_err) {
            dprintf(g_x64.diagnostic_fd, "vmia: %s\n", cpu_err);
            return 125;
        }
    }

    KernelProcess *root_proc = darwin_guest_process();
    darwin_guest_show_cpu(&g_x64.cpu);
    (void)kernel_signal_set_cpu(root_proc, &g_x64.cpu);

    g_x64.root = (CrossX64Process){
        .space = space,
        .process = root_proc,
        .first = &g_x64.root_thread,
    };
    kernel_futex_table_words(&g_x64.root.futex_words, darwin_guest_futex_table(root_proc), &kernel_block_hooks, 0);
    root_proc->futex_words = &g_x64.root.futex_words;
    atomic_init(&g_x64.root.map_gen, 1);
    atomic_init(&g_x64.root.live_threads, 1);
    exec_hooks_set(&space->memory, &cross_x64_exec_hooks, &g_x64.root);
    darwin_guest_set_signal_engine(&cross_x64_signal_engine);

    CrossX64Thread *main_t = &g_x64.root_thread;
    memset(main_t, 0, sizeof(*main_t));
    main_t->proc = &g_x64.root;
    x86_cpu_state_init(&main_t->st, &g_x64.env);
    main_t->st.rip = entry.value;
    main_t->st.gpr[X86_RSP] = sp.value;
    main_t->dthread.tid = root_proc->pid;

    DarwinGuestThread *previous = darwin_guest_thread_current();
    if (previous) {
        main_t->dthread.task = previous->task;
        kernel_seccomp_retain(atomic_load(&main_t->dthread.task.seccomp));
        darwin_guest_thread_detach(previous);
    } else {
        main_t->dthread.task.process = root_proc;
    }
    darwin_guest_thread_attach(&main_t->dthread, pthread_self());
    darwin_guest_thread_enter(&main_t->dthread);
    kernel_current = &main_t->dthread.task;

    if (cross_x64_ensure_jit(main_t, CROSS_X64_ROOT_JIT_BYTES) != 0) {
        dprintf(g_x64.diagnostic_fd, "vmia: cannot allocate MAP_JIT arena for x86-64 IR JIT\n");
        return 125;
    }

    if (sigsetjmp(main_t->exit_jmp, 0) != 0) {
        cross_x64_finish_thread(main_t);
        // Main thread exited while sibling threads or child processes continue running:
        // park this pthread so its storage stays valid until the last survivor exits.
        pthread_exit(NULL);
    }

    cross_x64_run_loop(main_t);
    cross_x64_dump_stats();
    return g_x64.root.exit_code;
}

#endif
