// Linux AArch64 guest processes on WebAssembly (wasm32-wasi): core/ with the no-MMU Wasm host
// (host/nommu/, host/wasm/), the SSA IR threaded superblock interpreter (arch/ir/ir_interp.c),
// and the AArch64 IR front end (arch/aarch64/lift.c).
//
// Exports the same Wasm embedder interface as worker/wasm_x86_64.c (vmia_alloc, vmia_free,
// vmia_image, vmia_image_source, vmia_stdin, vmia_stdin_end, vmia_resize, plus cli/embed.c's
// vmia_main / vmia_step), so runtime/embed/js/vmia.mjs and node.mjs run it unchanged.

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "arch/aarch64/cpu_state.h"
#include "arch/aarch64/lift.h"
#include "arch/ir/ir_cache.h"
#include "arch/ir/wasm.h"
#include "core/event/epoll.h"
#include "core/event/futex.h"
#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/event/wake.h"
#include "core/fd/sys_file.h"
#include "core/fs/imagefs.h"
#include "core/fs/mount_plan.h"
#include "core/host.h"
#include "core/instance/instance.h"
#include "core/instance/launch.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/net/dns.h"
#include "core/net/egress.h"
#include "core/net/socket.h"
#include "core/sched/sched.h"
#include "core/snapshot/snapshot.h"
#include "core/task/clock.h"
#include "core/task/exec_hooks.h"
#include "core/task/execve.h"
#include "core/task/inprocess.h"
#include "core/task/process_set.h"
#include "core/task/program.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/tty/pty.h"
#include "core/util/debug_options.h"
#include "display/display_wasm.h"
#include "display/gui.h"
#include "display/wayland_kernel.h"
#include "display/x11_kernel.h"
#include "host/nommu/events.h"
#include "host/nommu/guest_stdio.h"
#include "host/nommu/host_system.h"
#include "host/nommu/mem_ops.h"
#include "host/nommu/snapshot_lazy.h"
#include "host/wasm/home.h"
#include "host/wasm/linear_memory.h"
#include "host/wasm/memory.h"
#include "host/wasm/net_look.h"
#include "host/wasm/slices.h"
#include "worker/nommu_aarch64.h"
#include "worker/wasm_aot_rt.h"
#include "worker/wasm_burst.h"
#include "worker/wasm_fast_path.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__wasm__)
#define WASM_EXPORT(name) __attribute__((export_name(name)))
#define WASM_IMPORT(name) __attribute__((import_module("vmia"), import_name(name)))
#else
#define WASM_EXPORT(name)
#define WASM_IMPORT(name)
#endif

enum {
    HOST_PROCESS = 1,
    SLICE_BLOCKS = 256,
    AOT_SLICE_BLOCKS = 65536,
    CACHE_BITS = 13,                 // 8192 IR cache slots
    CACHE_BUDGET = 16 * 1024 * 1024, // 16 MiB IR cache
    HELPER_CACHE_BITS = 12,
    HELPER_CACHE_BUDGET = 4 * 1024 * 1024,
    SIGSEGV_ = 11,
};

typedef struct WasmA64Process WasmA64Process;
typedef struct WasmA64Thread WasmA64Thread;

static _Thread_local uint32_t tls_worker_id;
static _Thread_local WasmA64Process *aot_running;
static _Thread_local WasmA64Thread *aot_running_thread;

typedef struct WasmA64Thread {
    KernelSchedThread sched;
    WasmHostThread host;
    KernelTask task;
    WasmA64Process *process;
    AArch64CpuState s;
    IrInterp interp;
    IrWasmContext aot_ctx;
    uint64_t aot_ctx_gen;
    int aot_ctx_valid;
    GuestContext regs;
    _Alignas(16) unsigned char vbuf[32][16];
    GuestSyscall call;
    uint64_t clear_child_tid;
    int parked;
    int held;
    int quiescing; // its fork keeps the process's other threads out of guest code (fork_quiesce)
    struct WasmA64Thread *next_gone;
} WasmA64Thread;

struct WasmA64Process {
    KernelProcess process;
    WasmSpace space;
    GuestFdTable files;
    KernelFiles kernel_files;
    KernelEpollRegistry epolls;
    GuestSockets sockets;
    KernelFutexTable futexes;
    KernelProgram program;
    WasmA64Thread main_thread;
    unsigned live_threads;
    unsigned pending_gone; // its threads that end or ended, and are not let go of yet (end_thread, let_go)
    int ended;
    int exit_code;
    _Atomic uint64_t generation;
    WasmQuiesce quiesce; // its threads in guest code, and a fork that keeps them out (fork_quiesce)
    uint64_t serial;
    // Dynamic Wasm AOT state (shared worker/wasm_aot_rt.h)
    WasmAotJumps jumps;
    WasmAotLiveState aot_live;
};

static struct {
    const RunSpec *spec;
    GuestCpuModel cpu;
    GuestCpuAux cpu_aux;
    GuestIsaPolicy isa;
    char cpu_features[256];
    AArch64CpuEnv env;
    KernelInstanceShared *shared;
    KernelLocalInstance instance;
    KernelEgressConfig egress;
    KernelMountTable mounts;
    KernelImageFs image;
    KernelImageBlockCache image_cache;
    int image_lazy;
    WasmStdio stdio;
    DisplayGui *display;
    X11Kernel *x11;
    HostDisplayCallbacks wl_cb;
    HostDisplayCallbacks x11_cb;
    KernelSched sched;
    KernelInprocess inprocess;
    IrCache cache;
    IrCache helper_caches[MAX_WASM_WORKERS];
    int helper_cache_ready[MAX_WASM_WORKERS];
    KernelMutex gone_lock;
    KernelMutex mt_lock;
    KernelCond mt_start_cond;
    _Atomic int mt_ready;
    _Atomic int home_wanted; // wasm_home_wanted: the slice the first worker runs ends soon
    _Atomic uint32_t mt_aot_sync_gen;
    WasmA64Process *first;
    _Atomic uint64_t processes_made; // for WasmA64Process.serial: several workers may fork at once
    WasmA64Thread *gone;
    _Atomic int finished;
    int status;
    int started;
    uint64_t interpreted;
    uint64_t aot_ran;
    uint64_t aot_calls;
    uint64_t aot_accesses;
    uint64_t aot_helpers;
    uint64_t aot_modules;
    uint64_t aot_compiled;
    int aot_off;
    int aot_stats;
    WasmAotHitTable hits;
    WasmAotGlobalCache gcache;
    SnapshotSource snap_source;
    WasmSnapshotImportSource snap_src;
    SnapshotBlockCache snap_cache;
    int snap_cache_ready;
    char snapshot_error[256]; // why the last vmia_snapshot_take gave nothing (vmia_snapshot_error)
} worker;

static const char *const sandboxes[] = {"none", NULL};
const RunHost instance_host = {
    .platform = "linux/arm64",
    .sandboxes = sandboxes,
    .images = true,
    .gui = true,
    .gui_screen = true,
    .relay_egress = true,
    .snapshot = true,
};

static const DebugOptionInfo aarch64_debug_options[] = {
    {"core-layout", NULL, "use 47-bit core address layout"},
    {"wayland", NULL, "with --gui: trace Wayland protocol messages"},
    {"unimpl", NULL, "print unimplemented/illegal AArch64 instruction words on SIGILL"},
    {"aot", "off|stats|check-loops", "off: run every block in the interpreter; stats: print AOT vs interpreter block counts; check-loops: look at each address of the loops made to look at none, and trap where one is wrong"},
    {"jit-budget", "MIB", "the live JIT keeps modules of at most this many MiB of WebAssembly (a whole number from 0 to 4096; 0 or not given: 64), letting go of the oldest beyond"},
    {NULL, NULL, NULL},
};
const DebugOptionInfo *const instance_debug_options[] = {aarch64_debug_options, NULL};

static inline WasmA64Thread *thread_of(KernelTask *task) {
    return (WasmA64Thread *)((char *)task - offsetof(WasmA64Thread, task));
}

static inline WasmA64Process *process_of(KernelProcess *process) {
    return (WasmA64Process *)((char *)process - offsetof(WasmA64Process, process));
}

static inline KernelInprocessChild child_of(WasmA64Process *self) {
    return (KernelInprocessChild){
        .host = self,
        .process = &self->process,
        .task = &self->main_thread.task,
        .files = &self->files,
        .kernel_files = &self->kernel_files,
    };
}

static void finish(int status) {
    if (!atomic_exchange_explicit(&worker.finished, 1, memory_order_acq_rel)) {
        worker.status = status;
        kernel_sched_notify(&worker.sched);
        kernel_mutex_lock(&worker.mt_lock);
        kernel_cond_broadcast(&worker.mt_start_cond);
        kernel_mutex_unlock(&worker.mt_lock);
    }
}

// As worker/wasm_x86_64.c's: a thread whose slice another worker is still ending (the scheduler has it
// until gone_done) stays on the list, and its process with it.
static void let_go(void) {
    kernel_mutex_lock(&worker.gone_lock);
    WasmA64Thread *ready = NULL, *keep = NULL;
    for (WasmA64Thread *t = worker.gone, *next; t; t = next) {
        next = t->next_gone;
        WasmA64Thread **list = atomic_load_explicit(&t->sched.gone_done, memory_order_acquire) ? &ready : &keep;
        t->next_gone = *list;
        *list = t;
    }
    worker.gone = keep;
    kernel_mutex_unlock(&worker.gone_lock);
    while (ready) {
        WasmA64Thread *t = ready;
        ready = t->next_gone;
        WasmA64Process *self = t->process;
        ir_interp_destroy(&t->interp);
        kernel_task_release(&t->task);
        kernel_mutex_lock(&worker.gone_lock);
        --self->pending_gone;
        int last = self->ended && !self->live_threads && !self->pending_gone;
        kernel_mutex_unlock(&worker.gone_lock);
        if (t != &self->main_thread) free(t);
        if (last && kernel_inprocess_ends_alone(&worker.inprocess, &self->process)) {
            KernelInprocessChild child = child_of(self);
            kernel_inprocess_end(&worker.inprocess, &child, self->exit_code);
        }
    }
}

// ---- Dynamic Wasm AOT (shared worker/wasm_aot_rt.h) -----------------------------------------------

static size_t fetch_code(void *ctx, uint64_t pc, unsigned char *out, size_t max);
static int writable_code(void *ctx, uint64_t pc, size_t len);
static int lift_a64_cut(IrCodeCopy *code, IrBlock *b, uint64_t pc, const IrCuts *cuts);

static KernelProcess *live_process(void *ctx);

static const WasmAotLiftOps a64_lift_ops = {
    .guest = &aarch64_ir_guest,
    .process = live_process,
    .lift = lift_a64_cut,
    .read_code = fetch_code,
    .writable = writable_code,
    .fetch = fetch_code,
    .align_mask = 3u,
};

// As worker/wasm_x86_64.c's.
static inline uint64_t proc_ctx_gen(const WasmA64Process *p) {
    return atomic_load_explicit(&p->generation, memory_order_acquire) + wasm_space_moves(&p->space);
}

static void forget_moved(WasmA64Thread *t) {
    if (t && proc_ctx_gen(t->process) != t->aot_ctx_gen) wasm_aot_ctx_forget_pages(&t->aot_ctx);
}

// In-module zero-exit syscall fast path (Wasm FN_HELPER id=0x2000) for Linux AArch64.
// Dispatches strictly non-blocking syscalls directly through core/'s linux_aarch64_syscall()
// without exiting the Wasm module; x0 is at offset 0 so wasm.c reloads it in-place. Of them, within a
// burst that holds the address space (vmia-mt.wasm), those that take no other lock (worker/wasm_burst.h).
static uint64_t aot_fast_syscall(WasmA64Thread *t, uint64_t next_pc) {
    if (!t || wasm_host_kick_waits(&t->host) || t->task.exiting) return 0;
    // Another thread's first write moved a chunk (forget_moved): the module leaves, and its next
    // entry prepares the context anew.
    if (proc_ctx_gen(t->process) != t->aot_ctx_gen) return 0;
    uint64_t nr = t->s.x[8];
    if (atomic_load_explicit(&t->task.seccomp, memory_order_relaxed) != NULL) return 0;
    // Try-Fast uncontended FUTEX_WAIT / FUTEX_WAIT_BITSET: if *uaddr != val, return -EAGAIN directly.
    if (nr == 98 && ((t->s.x[1] & 0x7fu) == 0u || (t->s.x[1] & 0x7fu) == 9u) && (t->s.x[0] & 3u) == 0) {
        uint32_t cur = 0;
        void *held = wasm_memory_hold(&t->process->process);
        int read = guest_copy_in(&t->process->space.memory, t->s.x[0], &cur, 4);
        wasm_memory_release(held);
        if (read == 0 && cur != (uint32_t)t->s.x[2]) {
            t->s.x[0] = (uint64_t)(int64_t)-11; // -EAGAIN
            t->s.pc = next_pc;
            return 1;
        }
        return 0;
    }
    int rootfs_fd = 0;
#ifndef __wasm_atomics__
    if (nr >= 63 && nr <= 66) {
        const GuestFdResource *res = guest_fd_get(&t->process->files, (int)(int32_t)t->s.x[0]);
        rootfs_fd = (res && res->kind == GUEST_FILE_ROOTFS);
    }
#endif
    if (!wasm_aot_fast_syscall_ok_aarch64(nr, t->s.x[1], t->s.x[3], rootfs_fd)) return 0;
    if (!wasm_burst_syscall_ok(&t->task, GUEST_AARCH64, nr)) return 0;
    GuestSyscall call = {
        .number = nr,
        .args = {t->s.x[0], t->s.x[1], t->s.x[2], t->s.x[3], t->s.x[4], t->s.x[5]},
    };
    GuestSyscallResult result = linux_aarch64_syscall(&t->task, &call);
    if (result.exited || result.value == KERNEL_PARK) return 0;
    if (wasm_burst_syscall_end(&t->task, nr, result.value)) atomic_store(&t->host.kicked, 1);
    t->s.x[0] = (uint64_t)result.value;
    t->s.pc = next_pc;
    return 1;
}

// Host native libc intrinsic fast path (AAPCS64: x0..x2 args, x0 ret, x30 lr).
static uint64_t aot_native_intrinsic(WasmA64Process *self, AArch64CpuState *s, uint32_t kind) {
    if (!self || !s) return 0;
    uint64_t ret_val = s->x[0];
    if (!wasm_native_intrinsic_eval(&self->space.memory, kind, s->x[0], s->x[1], s->x[2], 4u, NULL, &ret_val))
        return 0;
    s->x[0] = ret_val;
    s->pc = s->x[30];
    return 1;
}

WASM_EXPORT("vmia_aot_helper") uint64_t vmia_aot_helper(uint32_t id, uint32_t state, uint64_t a, uint64_t b, uint64_t c) {
    ++worker.aot_helpers;
    if (id == 0x2000) {
        uint64_t done = aot_fast_syscall(aot_running_thread, a);
        forget_moved(aot_running_thread);
        return done;
    }
    if (id >= 0x1000 && id < 0x1010) {
        void *held = wasm_memory_hold(aot_running ? &aot_running->process : NULL);
        uint64_t done = aot_native_intrinsic(aot_running, (AArch64CpuState *)(uintptr_t)state, id - 0x1000);
        wasm_memory_release(held);
        forget_moved(aot_running_thread);
        return done;
    }
    if (id >= aarch64_ir_guest.helper_count || !aarch64_ir_guest.helpers[id]) return 0;
    return aarch64_ir_guest.helpers[id]->fn((void *)(uintptr_t)state, a, b, c);
}

WASM_EXPORT("vmia_aot_op") uint64_t vmia_aot_op(uint32_t opcode, uint64_t a, uint64_t b, uint64_t c) {
    return ir_wasm_op(opcode, a, b, c);
}

WASM_EXPORT("vmia_aot_access") uint32_t vmia_aot_access(uint32_t context, uint64_t address, uint32_t size) {
    ++worker.aot_accesses;
    void *held = wasm_memory_hold(aot_running ? &aot_running->process : NULL);
    uint32_t access = wasm_aot_access_common((IrWasmContext *)(uintptr_t)context,
                                             aot_running ? &aot_running->space : NULL, address, size);
    wasm_memory_release(held);
    return access;
}

// Within a burst (worker/wasm_burst.h): runs the block `fn` and what it goes on in.
static int aot_run(WasmA64Thread *t, uint32_t fn, int fuel, int *ran, IrExit *exit_out) {
    WasmA64Process *self = t->process;
    uint64_t gen = proc_ctx_gen(self);
    if (!t->aot_ctx_valid || t->aot_ctx_gen != gen) {
        uint32_t pg = (uint32_t)((gen + 1u) ^ (self->serial << 16));
        wasm_aot_ctx_prepare(&t->aot_ctx, &self->space, pg ? pg : 1u);
        t->aot_ctx_gen = gen;
        t->aot_ctx_valid = 1;
    }
    t->aot_ctx.state = (uint32_t)(uintptr_t)&t->s;
    t->aot_ctx.jumps = (uint32_t)(uintptr_t)self->jumps.entries;
    t->aot_ctx.jump_mask = self->jumps.mask;
    t->aot_ctx.fuel = fuel;
    t->aot_ctx.cross_depth = worker.gcache.wasm_flags & IR_WASM_F_CROSS_TAIL ? (uint32_t)IR_WASM_CROSS_TAILS : 0;
    wasm_aot_ctx_enter(&t->aot_ctx);
    ++worker.aot_calls;
    aot_running = self;
    aot_running_thread = t;
    uint32_t raw_kind = wasm_aot_call(fn, &t->aot_ctx, fuel);
    aot_running = NULL;
    aot_running_thread = NULL;
    (void)raw_kind;
    int used = fuel - t->aot_ctx.fuel;
    *ran = used > 0 ? used : 1;
    ir_wasm_exit(&t->aot_ctx, t->s.pc, exit_out);
    if (exit_out->kind == IR_EXIT_TRAP && exit_out->trap == IR_TRAP_CHANGED) { // the guest has written the block's code since
        wasm_aot_code_changed(&self->jumps, t->s.pc, exit_out->info);
        return -2;
    }
    if (exit_out->kind == IR_EXIT_FAULT) return -2; // fall back to interpreter for COW/cross-chunk/fault
    return exit_out->kind == IR_EXIT_JUMP ? AARCH64_EXIT_MISS : aarch64_cpu_exit(&t->s, exit_out);
}

// ---- Memory & Lifting -----------------------------------------------------------------------------

// Every read here of what the address space maps, from guest code's way past its direct path,
// the lift of its blocks and the code made of them, holds the address space as it is
// (wasm_memory_hold): another worker may be changing it for another of the process's threads. Within
// a burst it is held already, and these take nothing.
static size_t fetch_code(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    void *held = wasm_memory_hold(&((WasmA64Process *)ctx)->process);
    size_t n = nommu_aarch64_read_code(&((WasmA64Process *)ctx)->space.memory, pc, out, max);
    wasm_memory_release(held);
    return n;
}

static int writable_code(void *ctx, uint64_t pc, size_t len) {
    void *held = wasm_memory_hold(&((WasmA64Process *)ctx)->process);
    int result = nommu_aarch64_code_writable(&((WasmA64Process *)ctx)->space.memory, pc, len);
    wasm_memory_release(held);
    return result;
}

static KernelProcess *live_process(void *ctx) { return &((WasmA64Process *)ctx)->process; }

// As the x86-64 worker's (wasm_x86_64.c).
static void mappings_changed(WasmA64Process *self) {
    atomic_fetch_add_explicit(&self->generation, 1, memory_order_release);
}

static void invalidate(void *backend, uint64_t start, size_t size) {
    WasmA64Process *self = backend;
    wasm_aot_jumps_invalidate_range(&self->jumps, start, size);
    mappings_changed(self);
}

static void no_op(void *backend) { (void)backend; }
static const ExecHooks exec_hooks = {.invalidate = invalidate, .host_block = no_op, .host_unblock = no_op};

static int lift_a64_cut(IrCodeCopy *code, IrBlock *b, uint64_t pc, const IrCuts *cuts) {
    const AArch64LiftSource from = {code, ir_code_fetch};
    AArch64LiftOptions opt = {.superblock = 1, .cuts = cuts};
    void *held = wasm_memory_hold(&((WasmA64Process *)code->ctx)->process);
    int rc = aarch64_lift_block(b, pc, &from, &opt);
    wasm_memory_release(held);
    return rc;
}

static int lift_a64(IrCodeCopy *code, IrBlock *b, uint64_t pc) { return lift_a64_cut(code, b, pc, NULL); }

// The block cache of the worker this thread runs on now: worker 0's, or a helper worker's own
// (vmia-mt.wasm), which it has before it runs a guest thread (helper_ready); a thread may run on
// another worker at its next step.
static IrCache *thread_cache(void) {
    uint32_t wid = tls_worker_id;
    return wid ? &worker.helper_caches[wid] : &worker.cache;
}

#ifdef __wasm_atomics__
// Whether helper worker `id` may run guest threads: only with a block cache of its own, never
// worker 0's, which worker 0 lifts into and lets go of blocks of without a lock. One it has no
// memory for it asks for again at its next step; until then it takes no thread, and the other
// workers run them (any worker takes any runnable thread, core/sched/sched.h).
static int helper_ready(uint32_t id) {
    if (!worker.helper_cache_ready[id] &&
        ir_cache_init(&worker.helper_caches[id], HELPER_CACHE_BITS, HELPER_CACHE_BUDGET) == 0)
        worker.helper_cache_ready[id] = 1;
    return worker.helper_cache_ready[id];
}
#endif

static const IrInterpCode *block_at(WasmA64Process *self, IrCache *cache, uint64_t pc) {
    const IrCacheHost host = {self, &aarch64_ir_guest, fetch_code, NULL, lift_a64, &self->generation,
                              writable_code, self->serial, NULL}; // ir_cache compares writable code every time
    return ir_cache_block(cache, &host, pc);
}

static int memory_read(void *ctx, uint64_t addr, void *out, size_t size) {
    void *held = wasm_memory_hold(&((WasmA64Process *)ctx)->process);
    int fault = nommu_aarch64_memory_read(&((WasmA64Process *)ctx)->space.memory, addr, out, size);
    wasm_memory_release(held);
    return fault;
}

static int memory_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    WasmA64Process *self = ctx;
    void *held = wasm_memory_hold(&self->process);
    int fault = nommu_aarch64_memory_write(&self->space.memory, addr, in, size);
    wasm_memory_release(held);
    return fault;
}

static uint64_t read_cntvct(void *ctx) {
    (void)ctx;
    return (uint64_t)kernel_clock_monotonic_ns();
}

static void save_regs(WasmA64Thread *t) { nommu_aarch64_save_regs(&t->s, t->vbuf, &t->regs); }
static void load_regs(WasmA64Thread *t) { nommu_aarch64_load_regs(&t->s, &t->regs); }
static void call_from_regs(WasmA64Thread *t) { nommu_aarch64_call_from_regs(&t->s, &t->regs, &t->call); }

// ---- Thread end, syscalls, safe points, slice execution -------------------------------------------

static KernelSliceEnd end_thread(WasmA64Thread *t, int status) {
    KernelTask *task = &t->task;
    WasmA64Process *self = t->process;
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    // Counted before it leaves live_threads, not once it is on worker.gone: the last thread, which may
    // end on another worker in between, would find nobody else, and let_go free the process under this one.
    kernel_mutex_lock(&worker.gone_lock);
    ++self->pending_gone;
    kernel_mutex_unlock(&worker.gone_lock);
    kernel_task_exit(task);
    if (self->live_threads == 1) {
        self->ended = 1;
        self->exit_code = status;
        if (!kernel_inprocess_ends_alone(&worker.inprocess, &self->process)) finish(status & 0xff);
    }
    --self->live_threads;
    kernel_task_unlink(task);
    uint64_t word = t->clear_child_tid;
    if (word && guest_memory_prefix(&self->space.memory, (GuestAddress){word}, 4, GUEST_WRITE) == 4) {
        uint32_t zero = 0;
        guest_copy_out(&self->space.memory, word, &zero, sizeof zero);
        const uint64_t wake[6] = {word, 1 /* FUTEX_WAKE */, 1};
        kernel_futex_op_tid(&self->futexes, &self->space.memory, wake, NULL, (uint32_t)task->tid);
    }
    kernel_lock_release(task);
    kernel_mutex_lock(&worker.gone_lock);
    t->next_gone = worker.gone;
    worker.gone = t;
    kernel_mutex_unlock(&worker.gone_lock);
    return KERNEL_SLICE_GONE;
}

// Whether the call may have changed what the process's addresses are: brk, munmap, mremap, clone,
// execve, mmap, mprotect, madvise, shmat and shmdt.
static int call_moves_memory(uint64_t nr) {
    return nr == 214 || nr == 215 || nr == 216 || nr == 220 || nr == 221 || nr == 222 || nr == 226 || nr == 233 ||
           nr == 196 || nr == 197;
}

static int system_call(WasmA64Thread *t) {
    KernelTask *task = &t->task;
    GuestSyscallResult result = linux_aarch64_syscall(task, &t->call);
    // While the call still holds the address space: a thread that has it next sees that it changed.
    if (call_moves_memory(t->call.number)) mappings_changed(t->process);
    if (result.value == KERNEL_PARK && !result.exited) {
        t->parked = 1;
        return KERNEL_SLICE_PARKED;
    }
    t->parked = 0;
    if (!result.exited && kernel_syscall_exit(task, t->call.number, result.value))
        atomic_store(&t->host.kicked, 1);
    if (!result.exited && task->exiting) result = (GuestSyscallResult){.exited = GUEST_EXIT_THREAD};
    kernel_lock_release(task);
    if (result.exited == GUEST_EXIT_PROCESS && kernel_inprocess_ends_alone(&worker.inprocess, task->process)) {
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        kernel_process_end_request(task->process, ((int32_t)result.value & 0xff) << 8);
        kernel_process_end_apply(task->process);
        kernel_lock_release(task);
    }
    if (result.exited == GUEST_EXIT_PROCESS && !kernel_inprocess_ends_alone(&worker.inprocess, task->process)) {
        finish((int)result.value & 0xff);
        return end_thread(t, (int)result.value);
    }
    if (result.exited) return end_thread(t, (int)result.value);
    load_regs(t);
    return kernel_task_take_yield(task) ? KERNEL_SLICE_YIELD : -1;
}

static int safe_point(WasmA64Thread *t, const int fault[2], uint64_t address) {
    KernelTask *task = &t->task;
    save_regs(t);
    if (!t->held) {
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        if (task->exiting) {
            kernel_lock_release(task);
            return end_thread(t, 0);
        }
        task->regs = &t->regs;
        if (fault) kernel_signal_fault(task, fault[0], fault[1], address);
        else kernel_signal_deliver(task);
    }
    if (kernel_signal_hold(task, &t->regs, &t->sched.hold)) {
        t->held = 1;
        return KERNEL_SLICE_HELD;
    }
    t->held = 0;
    task->regs = NULL;
    kernel_lock_release(task);
    if (task->exiting) return end_thread(t, 0);
    load_regs(t);
    return -1;
}

static KernelSliceEnd run_slice_on(void *context, KernelSchedThread *thread) {
    (void)context;
    WasmA64Thread *t = (WasmA64Thread *)thread;
    WasmA64Process *self = t->process;
    kernel_current = &t->task;
    int end = -1;
    if (t->parked) end = system_call(t);
    else if (t->held || wasm_host_kicked(&t->host) || t->task.exiting) end = safe_point(t, NULL, 0);
    const IrMemory memory = {self, 0, 0, memory_read, memory_write, &self->space.paged.view};

    const int use_aot = !worker.aot_off && tls_worker_id == 0;
    const int slice_limit = use_aot ? AOT_SLICE_BLOCKS : SLICE_BLOCKS;
    for (int blocks = 0; end < 0 && blocks < slice_limit && !atomic_load_explicit(&worker.finished, memory_order_acquire);
         ++blocks) {
        if (tls_worker_id == 0 && atomic_load_explicit(&worker.home_wanted, memory_order_relaxed)) {
            atomic_store_explicit(&worker.home_wanted, 0, memory_order_relaxed);
            break; // something waits for what the first worker does between its slices
        }
        // In guest code until wasm_guest_leave (worker/wasm_x86_64.c's run_slice_on, fork_quiesce).
        wasm_guest_enter(&self->quiesce);
        // The block is found, or lifted, in the burst that runs it (worker/wasm_burst.h): of the
        // mappings as they are.
        wasm_burst_begin(&t->task);
        uint64_t pc = t->s.pc;
        IrExit exit;
        int ran = 1;
        int kind = 0;
        uint32_t aot_fn = use_aot ? wasm_aot_jumps_lookup(&self->jumps, pc) : 0;
        if (aot_fn) {
            kind = aot_run(t, aot_fn, wasm_burst_fuel(slice_limit - blocks, WASM_BURST_BLOCKS), &ran, &exit);
            const uint32_t spun = t->aot_ctx.spun;
            if (t->aot_ctx.spun) {
                t->aot_ctx.spun = 0;
                kernel_sched_give_up(&t->sched);
            }
            if (kind != -2) {
                wasm_burst_end(&t->task);
                worker.aot_ran += (uint64_t)ran;
                blocks += ran - 1;
                if (exit.kind == IR_EXIT_JUMP && !spun &&
                    wasm_aot_crossed(&self->aot_live, &worker.gcache, &self->jumps, aot_fn, t->s.pc, t->aot_ctx.fuel))
                    wasm_aot_live_consolidate(&self->jumps, &self->aot_live, &worker.gcache, self, &a64_lift_ops,
                                              &worker.aot_modules);
            } else {
                // Slow-path fault (COW page split, cross-chunk access, or real fault):
                // re-run from the faulting PC in the interpreter and refresh aot_ctx.
                pc = t->s.pc;
                t->aot_ctx_valid = 0;
                aot_fn = 0;
            }
        }
        if (!aot_fn) {
            IrCache *cache = thread_cache();
            const IrInterpCode *code = block_at(self, cache, pc);
            if (!code) {
                fprintf(stderr, "vmia-aarch64: no memory for block at %#llx\n", (unsigned long long)pc);
                abort();
            }
            uint64_t gen = atomic_load_explicit(&self->generation, memory_order_acquire);
            uint64_t kept = proc_ctx_gen(self);
            if (t->interp.tlb_gen != kept) {
                ir_interp_invalidate(&t->interp);
                t->interp.tlb_gen = kept;
            }
            // The links lead into blocks of the cache that gave `code`: not into another worker's,
            // whose blocks that worker may have let go of since this thread ran there.
            ir_cache_links(&t->interp, cache, self->serial, gen, 0);
            if (!ir_interp_linked(&t->interp, pc, code)) {
                int ro = 1;
                for (uint32_t r = 0; r < code->block->nranges; ++r)
                    if (writable_code(self, code->block->ranges[r].pc, code->block->ranges[r].len)) {
                        ro = 0;
                        break;
                    }
                if (ro) ir_interp_link(&t->interp, pc, code);
            }
            uint64_t path[WASM_AOT_CHAIN];
            // Short where the blocks it goes through are counted to be compiled (`path`).
            int budget = wasm_burst_fuel(slice_limit - blocks, WASM_BURST_INTERPRETED);
            if (use_aot && budget > WASM_AOT_CHAIN) budget = WASM_AOT_CHAIN;
            kind = ir_interp_exec_chain(&t->interp, code, &t->s, &memory, &exit, budget, &ran, use_aot ? path : NULL);
            wasm_burst_end(&t->task);
            worker.interpreted += (uint64_t)(ran > 0 ? ran : 1);
            blocks += ran > 0 ? ran - 1 : 0;
            if (use_aot && !kind) {
                uint64_t hit_serial = self->serial ^ ((uint64_t)self->jumps.alloc_gen << 24);
                wasm_aot_record_path(&worker.hits, hit_serial, path, ran, &exit);
                int action = wasm_aot_visit(&self->aot_live, &worker.hits, hit_serial, pc, 2u, ran, 0);
                if (action != WASM_JIT_WAIT)
                    wasm_aot_live_compile_hot(&self->jumps, &self->aot_live, &worker.gcache, self, &a64_lift_ops,
                                              &worker.hits, hit_serial, pc, action == WASM_JIT_FLUSH, 0, &worker.aot_modules,
                                              &worker.aot_compiled);
            }
            if (kind == 0) kind = exit.kind == IR_EXIT_JUMP ? AARCH64_EXIT_MISS : aarch64_cpu_exit(&t->s, &exit);
        }
        wasm_guest_leave(&self->quiesce);

        if (kind == AARCH64_EXIT_SYSCALL) {
            save_regs(t);
            call_from_regs(t);
            end = system_call(t);
        } else if (kind == AARCH64_EXIT_TRAP) {
            if (debug_option("unimpl")) {
                fprintf(stderr, "vmia-aarch64: TRAP pid=%d sig=%llu code=%llu addr=%#llx pc=%#llx x30=%#llx sp=%#llx\n",
                        self->process.pid, (unsigned long long)t->s.exit_info[0], (unsigned long long)t->s.exit_info[1],
                        (unsigned long long)t->s.exit_info[2], (unsigned long long)t->s.pc,
                        (unsigned long long)t->s.x[30], (unsigned long long)t->s.sp);
            }
            int fault[2] = {(int)t->s.exit_info[0], (int32_t)t->s.exit_info[1]};
            end = safe_point(t, fault, t->s.exit_info[2]);
        } else if (kind < 0) {
            fprintf(stderr, "vmia-aarch64: interpreter out of memory\n");
            abort();
        }
        if (end < 0 && wasm_host_kicked(&t->host)) end = safe_point(t, NULL, 0);
    }
    kernel_current = NULL;
    return end < 0 ? KERNEL_SLICE_YIELD : (KernelSliceEnd)end;
}

// Worker 0 reads the jump tables without their lock while it runs a slice: an entries array let go
// of meanwhile waits for the slice's end (wasm_aot_live_enter, refactor/39-aot.md section 10.14).
// And every worker says that it is in one (host/wasm/slices.h).
static KernelSliceEnd run_slice(void *context, KernelSchedThread *thread) {
    uint32_t wid = tls_worker_id;
    wasm_slice_begin(wid);
    if (!wid) wasm_aot_live_enter(&worker.gcache);
    KernelSliceEnd end = run_slice_on(context, thread);
    if (!wid) wasm_aot_live_leave(&worker.gcache);
    wasm_slice_end(wid);
    return end;
}

// ---- Host / Scheduler / Inprocess wiring ----------------------------------------------------------

static WasmHostThread *host_thread_of(KernelTask *task) { return &thread_of(task)->host; }

static void default_action(int signal) {
    static const int stops[] = {19, 20, 21, 22};
    for (size_t i = 0; i < sizeof stops / sizeof stops[0]; ++i)
        if (signal == stops[i]) return;
    finish(128 + signal);
}

static int end_alone(KernelProcess *process, int signal) {
    return kernel_inprocess_end_signal(&worker.inprocess, process, signal);
}

static const WasmHostWorker host_worker = {
    .thread_of = host_thread_of, .default_action = default_action, .end_alone = end_alone,
};

int wasm_at_home(void) { return tls_worker_id == 0; }
void wasm_home_wanted(void) {
#ifdef __wasm_atomics__
    atomic_store_explicit(&worker.home_wanted, 1, memory_order_release); // a guest thread it runs
    kernel_cond_broadcast(&worker.sched.wakeup); // and when it sleeps
#endif
}

static void sched_idle(void *context, const KernelSchedNative *natives, size_t count, int64_t deadline_ns) {
    (void)context;
    (void)deadline_ns;
    wasm_net_look(natives, count);
}
static int sockets_moved(void) {
    size_t count;
    const KernelSchedNative *natives = kernel_sched_natives(&worker.sched, &count);
    return count && wasm_net_look(natives, count) > 0;
}
static const KernelSchedHost sched_host = {.caps = {0}, .idle = sched_idle};

static int64_t process_id(void) { return kernel_current ? kernel_current->process->pid : 1; }
static int64_t parent_process_id(void) {
    int32_t parent = kernel_ptable_parent(&worker.instance.processes, (int32_t)process_id());
    return parent < 0 ? 0 : parent;
}

static int install_program(WasmA64Process *self, WasmA64Thread *t) {
    return nommu_aarch64_install_program(&self->space, &worker.instance.instance, &self->program, MM_STACK_BYTES,
                                         &worker.cpu_aux, &worker.env, &t->s);
}

static void show_program(WasmA64Process *self) {
    if (self == worker.first) kernel_program_show(&worker.mounts.vfs, &self->program);
}

static int exec_replace(void *context, KernelTask *task, KernelProgram *program) {
    (void)context;
    WasmA64Thread *t = thread_of(task);
    WasmA64Process *self = t->process;
    wasm_aot_jumps_clear(&self->jumps);
    wasm_space_reset(&self->space);
    t->clear_child_tid = 0;
    kernel_program_release(&self->program);
    self->program = *program;
    *program = (KernelProgram){0};
    int error = install_program(self, t);
    if (error) return error;
    t->aot_ctx_valid = 0;
    self->aot_live = (WasmAotLiveState){0};
    if (!worker.aot_off) wasm_aot_global_preload(&worker.gcache, &self->jumps, self, &a64_lift_ops);
    show_program(self);
    t->s.tpidr_el0 = 0;
    save_regs(t);
    *task->regs = t->regs;
    return 0;
}
static const KernelExecHost exec_host = {.replace = exec_replace};

static int64_t exec_program(KernelTask *task, const uint64_t args[6]) {
    WasmA64Process *self = thread_of(task)->process;
    return kernel_execve(task, &self->kernel_files, &self->space.memory, args, &exec_host, NULL);
}

static const HostTask host_task;

static WasmA64Process *make_process(void) {
    WasmA64Process *self = calloc(1, sizeof(*self));
    if (!self) return NULL;
    if (wasm_space_init(&self->space, guest_abi_aarch64.page_size)) {
        free(self);
        return NULL;
    }
    wasm_aot_jumps_attach(&self->jumps, &worker.gcache);
    self->serial = atomic_fetch_add_explicit(&worker.processes_made, 1, memory_order_relaxed) + 1;
    self->space.memory.objects = worker.instance.instance.objects;
    exec_hooks_set(&self->space.memory, &exec_hooks, self);
    self->process.machine = GUEST_AARCH64;
    self->process.abi = &guest_abi_aarch64;
    self->process.host = wasm_host_system(&host_worker, &nommu_host_mem, &host_task);
    self->process.memory = &self->space.memory;
    self->process.files = &self->kernel_files;
    self->process.sockets = &self->sockets;
    self->process.instance = &worker.instance.instance;
    self->process.sched = &worker.sched;
    kernel_locks_init(&self->process.locks);
    kernel_futex_init(&self->futexes);
    self->sockets = (GuestSockets){
        .memory = &self->space.memory,
        .files = &self->files,
        .kernel_files = &self->kernel_files,
        .unlock = kernel_block_begin_current,
        .lock = kernel_block_end_current,
    };
    self->main_thread.process = self;
    self->main_thread.task = (KernelTask){.process = &self->process};
    ir_interp_init(&self->main_thread.interp);
    return self;
}

static void free_process(WasmA64Process *self) {
    wasm_aot_jumps_destroy(&self->jumps);
    ir_interp_destroy(&self->main_thread.interp);
    wasm_space_destroy(&self->space);
    kernel_program_release(&self->program);
    free(self);
}

static int process_new(void *context, KernelTask *creator, KernelInprocessChild *out) {
    (void)context;
    WasmA64Process *child = make_process();
    if (!child) return -LINUX_ENOMEM;
    if (creator) {
        WasmA64Process *parent = thread_of(creator)->process;
        if (parent->space.full_64bit) wasm_space_enable_64bit(&child->space);
        if (!worker.aot_off) {
            wasm_aot_jumps_clone(&child->jumps, &parent->jumps);
            child->aot_live = parent->aot_live;
        }
    }
    *out = child_of(child);
    return 0;
}

static MmSpace process_space(void *context, KernelProcess *process) {
    (void)context;
    return wasm_space_view(&process_of(process)->space);
}

static void space_forked(void *context, KernelInprocessChild *child, KernelProcess *parent) {
    (void)context;
    WasmA64Process *self = child->host, *from = process_of(parent);
    if (self->kernel_files.table == &self->files)
        wasm_events_registry_init(&self->epolls, &self->files);
    self->space.brk_start = from->space.brk_start;
    self->space.brk = from->space.brk;
}

static int thread_fork(void *context, KernelTask *parent, KernelInprocessChild *child, const KernelCloneArgs *request) {
    (void)context;
    WasmA64Thread *from = thread_of(parent), *first = &((WasmA64Process *)child->host)->main_thread;
    first->s = from->s;
    first->s.x[0] = 0;
    if (request->stack) first->s.sp = request->stack;
    if (request->flags & KERNEL_CLONE_SETTLS) first->s.tpidr_el0 = request->tls;
    first->clear_child_tid = (request->flags & KERNEL_CLONE_CHILD_CLEARTID) ? request->child_tid : 0;
    return 0;
}

static int load_program(void *context, KernelInprocessChild *child, void *program) {
    (void)context;
    WasmA64Process *self = child->host;
    self->program = *(KernelProgram *)program;
    return install_program(self, &self->main_thread);
}

static int64_t thread_start(void *context, KernelInprocessChild *child, int at_program) {
    (void)context;
    (void)at_program;
    WasmA64Process *self = child->host;
    self->live_threads = 1;
    kernel_task_link(&self->main_thread.task);
    kernel_sched_add(&worker.sched, &self->main_thread.sched, &self->main_thread.task);
    return HOST_PROCESS;
}

static void process_release(void *context, KernelInprocessChild *child) {
    (void)context;
    free_process(child->host);
}

static const KernelInprocessOps inprocess_ops = {
    .process_new = process_new,
    .space = process_space,
    .space_forked = space_forked,
    .thread_fork = thread_fork,
    .load = load_program,
    .thread_start = thread_start,
    .process_release = process_release,
};

static int64_t fork_process(KernelTask *task, const uint64_t args[6]) {
    KernelCloneArgs request = {
        .flags = args[0] & ~(uint64_t)(KERNEL_CLONE_VM | KERNEL_CLONE_VFORK),
        .stack = args[1],
        .parent_tid = args[2],
        .child_tid = args[3],
        .tls = args[4],
    };
    if (!task->regs) return -LINUX_ENOSYS;
    save_regs(thread_of(task));
    return kernel_inprocess_fork(&worker.inprocess, task, &request, (int32_t)args[5]);
}

static int64_t clone_thread(KernelTask *task, const uint64_t args[6]) {
    WasmA64Thread *parent = thread_of(task);
    WasmA64Process *self = parent->process;
    KernelCloneArgs request = {
        .flags = args[0], .stack = args[1], .parent_tid = args[2], .child_tid = args[3], .tls = args[4],
    };
    WasmA64Thread *child = calloc(1, sizeof(*child));
    if (!child) return -LINUX_ENOMEM;
    child->process = self;
    ir_interp_init(&child->interp);
    kernel_task_clone(&child->task, task, 1);
    int files_error = kernel_task_clone_files(&child->task, task, request.flags);
    if (files_error) {
        kernel_task_release(&child->task);
        ir_interp_destroy(&child->interp);
        free(child);
        return files_error;
    }
    child->task.tid = (int32_t)args[5];
    child->s = parent->s;
    child->s.x[0] = 0;
    if (request.stack) child->s.sp = request.stack;
    if (request.flags & KERNEL_CLONE_SETTLS) child->s.tpidr_el0 = request.tls;
    if (request.flags & KERNEL_CLONE_CHILD_CLEARTID) child->clear_child_tid = request.child_tid;
    ++self->live_threads;
    kernel_task_link(&child->task);
    kernel_sched_add(&worker.sched, &child->sched, &child->task);
    return HOST_PROCESS;
}

static void task_thread_bases(KernelTask *task, int set, uint64_t bases[2]) {
    WasmA64Thread *t = thread_of(task);
    if (set) t->s.tpidr_el0 = bases[0];
    else {
        bases[0] = t->s.tpidr_el0;
        bases[1] = 0;
    }
}

static int64_t task_set_tid_address(KernelTask *task, uint64_t address) {
    thread_of(task)->clear_child_tid = address;
    return 0;
}

static int64_t task_futex(KernelTask *task, const uint64_t args[6]) {
    WasmA64Process *self = thread_of(task)->process;
    return kernel_futex_op_tid(&self->futexes, &self->space.memory, args, NULL, (uint32_t)task->tid);
}

// HostTask.fork_quiesce and .fork_resume: as worker/wasm_x86_64.c's (refactor/34-wasm.md 4.0.1).
static int fork_quiesce(KernelTask *task) {
    WasmA64Thread *t = thread_of(task);
    if (t->process->live_threads > 1) {
        kernel_block_begin(task);
        wasm_quiesce_begin(&t->process->quiesce);
        kernel_block_end(task);
        t->quiescing = 1;
    }
    return 1;
}

static void fork_resume(KernelTask *task) {
    WasmA64Thread *t = thread_of(task);
    mappings_changed(t->process);
    if (t->quiescing) wasm_quiesce_end(&t->process->quiesce);
    t->quiescing = 0;
}

static const HostTask host_task = {
    .clone_thread = clone_thread,
    .fork = fork_process,
    .fork_quiesce = fork_quiesce,
    .fork_resume = fork_resume,
    .execve = exec_program,
    .futex = task_futex,
    .set_tid_address = task_set_tid_address,
    .thread_bases = task_thread_bases,
};

// ---- Wasm embedder exports ------------------------------------------------------------------------

WASM_EXPORT("vmia_jit_set_codegen")
void vmia_jit_set_codegen(uint32_t edge_regs) {
    uint32_t *flags = &worker.gcache.wasm_flags;
    *flags &= ~(uint32_t)IR_WASM_F_EDGE_REGS;
    if (edge_regs) *flags |= IR_WASM_F_EDGE_REGS;
}

WASM_EXPORT("vmia_aot_set_cross_tail")
void vmia_aot_set_cross_tail(uint32_t on) {
    if (on) worker.gcache.wasm_flags |= IR_WASM_F_CROSS_TAIL;
    else worker.gcache.wasm_flags &= ~(uint32_t)IR_WASM_F_CROSS_TAIL;
}

typedef struct WasmImage {
    char *name;
    unsigned char *bytes;
    size_t size;
    struct WasmImage *next;
} WasmImage;

static WasmImage *images;

WASM_EXPORT("vmia_alloc") void *vmia_alloc(size_t size) { return malloc(size ? size : 1); }
WASM_EXPORT("vmia_free") void vmia_free(void *pointer) { free(pointer); }

WASM_IMPORT("image_sha256") int wasm_image_sha256(const unsigned char *bytes, size_t size, unsigned char digest[32]);
WASM_IMPORT("image_read") int32_t wasm_image_read_import(uint64_t offset, uint32_t length, void *dst);

static int wasm_image_range_read_cb(void *ctx, uint64_t offset, size_t length, void *out) {
    (void)ctx;
    return wasm_image_read_import(offset, (uint32_t)length, out);
}

WASM_EXPORT("vmia_image_source") int vmia_image_source(const char *name, uint64_t size) {
    WasmImage *image = calloc(1, sizeof(*image));
    if (!image || !(image->name = strdup(name))) {
        free(image);
        return -1;
    }
    image->bytes = NULL;
    image->size = (size_t)size;
    image->next = images;
    images = image;
    return 0;
}

WASM_EXPORT("vmia_image") int vmia_image(const char *name, void *bytes, size_t size) {
    WasmImage *image = calloc(1, sizeof(*image));
    if (!image || !(image->name = strdup(name))) {
        free(image);
        return -1;
    }
    image->bytes = bytes;
    image->size = size;
    image->next = images;
    images = image;
    return 0;
}

WASM_EXPORT("vmia_stdin") int vmia_stdin(const void *data, size_t size) {
    return (int)wasm_stdio_push(&worker.stdio, data, size);
}
WASM_EXPORT("vmia_stdin_end") void vmia_stdin_end(void) { wasm_stdio_close_input(&worker.stdio); }
WASM_EXPORT("vmia_resize") int vmia_resize(unsigned cols, unsigned rows) {
    return wasm_stdio_resize(&worker.stdio, cols, rows);
}

WASM_EXPORT("vmia_tmp_write") int vmia_tmp_write(const char *name, const void *data, size_t size, uint32_t mode) {
    if (!name || !name[0] || strchr(name, '/')) return -LINUX_EINVAL;
    KernelOpened opened;
    int err = kernel_tmpfs_ops.open(&worker.mounts.vfs.tmp, (KernelFsNode){0}, name,
                                    KOPEN_WRONLY | KOPEN_CREAT | KOPEN_TRUNC, mode ? mode : 0755u, NULL, &opened);
    if (err) return err;
    size_t written = 0;
    const uint8_t *src = data;
    while (written < size) {
        int64_t n = opened.resource.ops->pwrite(opened.resource.metadata, src + written,
                                                size - written, (int64_t)written);
        if (n <= 0) {
            err = n < 0 ? (int)n : -LINUX_EIO;
            break;
        }
        written += (size_t)n;
    }
    kernel_opened_release(&opened);
    return err;
}

WASM_EXPORT("vmia_aot_counts") void vmia_aot_counts(uint64_t *out) {
    out[0] = worker.aot_ran;
    out[1] = worker.interpreted;
    out[2] = worker.aot_modules;
    out[3] = worker.aot_compiled;
}

// ---- Snapshots and restore (core/snapshot/snapshot.h) ---------------------------------------------

WASM_IMPORT("snapshot_size") uint64_t wasm_snapshot_size_import(void);
WASM_IMPORT("snapshot_read") int32_t wasm_snapshot_read_import(uint64_t offset, uint32_t length, void *dst);

static int wasm_snapshot_import_read_cb(void *ctx, uint64_t offset, size_t length, void *out) {
    (void)ctx;
    return wasm_snapshot_read_import(offset, (uint32_t)length, out);
}

static int wasm_stdio_snapshot_restore_cb(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in,
                                          GuestFdResource *out) {
    (void)restore;
    KernelSnapshotHostStream stream;
    int err = kernel_snapshot_get_host_stream(in, version, &stream);
    if (err) return err;
    return wasm_stdio_restore_stream(&worker.stdio, stream.stream, stream.flags, out);
}

static uint64_t wasm_snapshot_description_key(const GuestFdResource *file) {
    if (!file || !file->metadata) return 0;
    KernelObjectId id;
    if (kernel_tmpfs_share_file(file, NULL, 0, &id) > 0) return ((uint64_t)id.generation << 32) | id.index;
    return (uint64_t)(uintptr_t)file->metadata;
}

static int save_one_a64_process(WasmA64Process *self, SnapshotMemberRole role,
                                uint64_t (*desc_key)(const GuestFdResource *),
                                int (*emit)(void *, const void *, size_t), void *context, char *err_msg, size_t err_cap) {
    size_t count = 0;
    for (KernelTask *tk = self->process.tasks; tk; tk = tk->next_task) ++count;
    if (!count) {
        snprintf(err_msg, err_cap, "pid %d has no live thread", (int)self->process.pid);
        return -LINUX_ESRCH;
    }
    KernelSnapshotThread *threads = calloc(count, sizeof(*threads));
    if (!threads) return -LINUX_ENOMEM;
    size_t idx = 0;
    for (KernelTask *tk = self->process.tasks; tk; tk = tk->next_task) {
        WasmA64Thread *t = thread_of(tk);
        save_regs(t);
        if (t->parked) kernel_snapshot_prepare_parked(tk, self->process.abi, &t->regs, t->call.number);
        threads[idx++] = (KernelSnapshotThread){
            .task = tk,
            .regs = &t->regs,
            .tls = t->s.tpidr_el0,
            .clear_child_tid = t->clear_child_tid,
        };
    }
    MmSpace mm = wasm_space_view(&self->space);
    KernelSnapshotSave save = {
        .process = &self->process,
        .memory = &mm,
        .files = &self->kernel_files,
        .proc = &worker.mounts.vfs.proc,
        .cpu = &worker.cpu,
        .isa = &worker.isa,
        .brk_start = self->space.brk_start,
        .brk = self->space.brk,
        .threads = threads,
        .thread_count = count,
        .host = self,
        .session_member = role,
        .description_key = desc_key,
    };
    SnapshotWriter writer;
    snapshot_writer_init(&writer, emit, context);
    int err = kernel_snapshot_save(&save, &writer);
    snapshot_writer_release(&writer);
    free(threads);
    if (err) snprintf(err_msg, err_cap, "%s", save.message[0] ? save.message : "save failed");
    return err;
}

typedef struct {
    WasmA64Process *procs[SNAPSHOT_SESSION_LIMIT];
} WasmA64SessionSaveCtx;

static int wasm_a64_capture_member_cb(void *host, unsigned index, uint32_t pid, SnapshotMemberRole role,
                                      int (*emit)(void *, const void *, size_t), void *context,
                                      char *err_msg, size_t err_cap) {
    (void)pid;
    WasmA64SessionSaveCtx *ctx = host;
    return save_one_a64_process(ctx->procs[index], role,
                                role == SNAPSHOT_STANDALONE ? NULL : wasm_snapshot_description_key,
                                emit, context, err_msg, err_cap);
}

// Why a snapshot was not taken, as core says it (kernel_snapshot_session_save's message): kept for
// the embedder (vmia_snapshot_error), which says it as `vmia snapshot` says it natively ("no
// snapshot: ..."), rather than written into the guest's terminal.
static void *snapshot_refused(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void *snapshot_refused(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(worker.snapshot_error, sizeof(worker.snapshot_error), format, args);
    va_end(args);
    return NULL;
}

// The reason the last vmia_snapshot_take returned NULL, NUL-terminated in `out` (at most
// `capacity` bytes): its length, 0 when it was taken.
WASM_EXPORT("vmia_snapshot_error") uint32_t vmia_snapshot_error(char *out, uint32_t capacity) {
    if (!out || !capacity) return 0;
    snprintf(out, capacity, "%s", worker.snapshot_error);
    return (uint32_t)strlen(out);
}

WASM_EXPORT("vmia_snapshot_take") void *vmia_snapshot_take(uint32_t *out_size) {
    if (out_size) *out_size = 0;
    worker.snapshot_error[0] = 0;
    if (!worker.started || atomic_load_explicit(&worker.finished, memory_order_acquire) || !worker.first)
        return snapshot_refused("the guest is not running");

    WasmA64SessionSaveCtx ctx = {0};
    uint32_t pids[SNAPSHOT_SESSION_LIMIT] = {0};
    unsigned proc_count = 0;
    if (worker.first->process.tasks) {
        ctx.procs[proc_count] = worker.first;
        pids[proc_count++] = (uint32_t)worker.first->process.pid;
    }
    for (KernelProcess *kp = worker.inprocess.set.first; kp; kp = kp->set_next) {
        if (kp == &worker.first->process || !kp->tasks) continue;
        if (proc_count >= SNAPSHOT_SESSION_LIMIT)
            return snapshot_refused("the instance has more than %u processes", (unsigned)SNAPSHOT_SESSION_LIMIT);
        ctx.procs[proc_count] = process_of(kp);
        pids[proc_count++] = (uint32_t)kp->pid;
    }
    if (!proc_count) return snapshot_refused("the guest has no live process");

    char err_msg[256] = {0};
    SnapshotBuffer out_buf = {0};
    const KernelSnapshotSessionSaveOps ops = {.capture_member = wasm_a64_capture_member_cb};
    int err = kernel_snapshot_session_save(snapshot_collect, &out_buf, pids, proc_count, &ops, &ctx,
                                           err_msg, sizeof(err_msg));
    if (err || !out_buf.data) {
        free(out_buf.data);
        if (err_msg[0]) return snapshot_refused("%s", err_msg);
        return snapshot_refused("the snapshot failed (Linux errno %d)", -err);
    }
    if (out_size) *out_size = (uint32_t)out_buf.size;
    return out_buf.data;
}

typedef struct {
    WasmA64Process *process;
    KernelSnapshotRestoredThreads threads;
} WasmA64RestoreCtx;

typedef struct {
    WasmA64Process *leader;
    const RunSpec *spec;
    const char *remap;
    WasmA64Process *procs[SNAPSHOT_SESSION_LIMIT];
    MmSpace spaces[SNAPSHOT_SESSION_LIMIT];
    WasmA64RestoreCtx ctxs[SNAPSHOT_SESSION_LIMIT];
    unsigned restored_count;
} WasmA64SessionRestoreHost;

static const KernelSnapshotFileKind wasm_a64_host_kinds[] = {
    {KERNEL_SNAPSHOT_FILE_HOST_STREAM, KERNEL_SNAPSHOT_HOST_STREAM_VERSION,
     wasm_stdio_snapshot_restore_cb, NULL},
};

static int wasm_a64_restore_thread_cb(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record,
                                      KernelTask **task_out) {
    WasmA64RestoreCtx *ctx = restore->host;
    WasmA64Process *self = ctx->process;
    WasmA64Thread *t = NULL;
    if (ctx->threads.count == 0) {
        t = &self->main_thread;
    } else {
        t = calloc(1, sizeof(*t));
        if (!t) return -LINUX_ENOMEM;
        t->process = self;
        t->task = (KernelTask){.process = &self->process};
        aarch64_cpu_state_init(&t->s, &worker.env);
        ir_interp_init(&t->interp);
    }
    t->task.tid = (int32_t)record->tid;
    t->s.tpidr_el0 = record->tls;
    t->clear_child_tid = record->clear_child_tid;
    int err = kernel_snapshot_threads_add(&ctx->threads, t, record);
    if (err) {
        if (t != &self->main_thread) free(t);
        return err;
    }
    *task_out = &t->task;
    return 0;
}

static const GuestIsaTranslator a64_isa_translator = {.machine = GUEST_AARCH64};

static int wasm_a64_prepare_member_cb(void *host, unsigned index, uint32_t pid, int is_leader,
                                      const SnapshotSource *parent_source, uint64_t member_offset,
                                      KernelSnapshotRestore *restore_out, char *err_msg, size_t err_cap) {
    (void)pid;
    (void)parent_source;
    (void)member_offset;
    WasmA64SessionRestoreHost *h = host;
    WasmA64Process *proc = is_leader ? h->leader : make_process();
    if (!proc) {
        snprintf(err_msg, err_cap, "no memory for restored peer process");
        return -LINUX_ENOMEM;
    }
    if (!is_leader) {
        guest_fd_table_init(&proc->files);
        if (kernel_files_inherit(&h->leader->kernel_files, &proc->kernel_files, &proc->files, 0)) {
            free_process(proc);
            snprintf(err_msg, err_cap, "no memory for restored peer files");
            return -LINUX_ENOMEM;
        }
    }
    wasm_space_enable_64bit(&proc->space);
    wasm_events_registry_init(&proc->epolls, &proc->files);
    h->procs[index] = proc;
    h->spaces[index] = wasm_space_view(&proc->space);
    h->ctxs[index] = (WasmA64RestoreCtx){.process = proc};
    *restore_out = (KernelSnapshotRestore){
        .process = &proc->process,
        .memory = &h->spaces[index],
        .files = &proc->kernel_files,
        .epolls = &proc->epolls,
        .host_cpu = &worker.cpu,
        .translator = &a64_isa_translator,
        .host_kinds = wasm_a64_host_kinds,
        .host_kind_count = sizeof(wasm_a64_host_kinds) / sizeof(wasm_a64_host_kinds[0]),
        .remap = h->remap,
        .thread = wasm_a64_restore_thread_cb,
        .host = &h->ctxs[index],
    };
    return 0;
}

static int wasm_a64_finish_member_cb(void *host, unsigned index, uint32_t pid, int is_leader,
                                     KernelSnapshotRestore *restore, char *err_msg, size_t err_cap) {
    (void)pid;
    WasmA64SessionRestoreHost *h = host;
    WasmA64Process *proc = h->procs[index];
    WasmA64RestoreCtx *ctx = &h->ctxs[index];
    if (!ctx->threads.count) {
        snprintf(err_msg, err_cap, "snapshot member has no thread");
        return -LINUX_EINVAL;
    }
    if (is_leader) {
        worker.cpu = restore->cpu;
        guest_cpu_auxv(&worker.cpu, &worker.cpu_aux);
        guest_cpu_features_text(&worker.cpu, worker.cpu_features, sizeof(worker.cpu_features));
    }
    proc->space.brk_start = restore->brk_start;
    proc->space.brk = restore->brk;
    kernel_signal_set_cpu(&proc->process, &worker.cpu);

    for (size_t i = 0; i < ctx->threads.count; ++i) {
        WasmA64Thread *t = ctx->threads.threads[i].thread;
        t->regs = (GuestContext){.v = t->vbuf};
        int dec_err = guest_abi_aarch64.context_decode(&t->regs, ctx->threads.threads[i].regs,
                                                       ctx->threads.threads[i].regs_size);
        if (dec_err) {
            kernel_snapshot_threads_release(&ctx->threads);
            snprintf(err_msg, err_cap, "cannot decode snapshot thread registers");
            return dec_err;
        }
        load_regs(t);
        proc->live_threads++;
        kernel_task_link(&t->task);
        kernel_sched_add(&worker.sched, &t->sched, &t->task);
    }
    kernel_snapshot_threads_release(&ctx->threads);
    // The restored process table knows no host of any process (snapshot_process_table.c,
    // take_record): each says it runs here, the leader too, or no signal of a process group (the
    // terminal's SIGINT, SIGWINCH; kill(0, ...)) reaches it (process_table.c, signal_group).
    if (!is_leader) kernel_process_set_add(&worker.inprocess.set, &proc->process);
    (void)kernel_ptable_set_host(worker.instance.instance.processes, proc->process.pid, HOST_PROCESS, 0);
    h->restored_count = index + 1;
    return 0;
}

static int fail(const char *message);

static int restore_wasm_snapshot(WasmA64Process *self, const RunSpec *spec) {
    uint64_t snap_size = wasm_snapshot_size_import();
    if (!snap_size) return fail("restore requires vmia.snapshotSource(size, readRange)");
    wasm_snapshot_source_import_init(&worker.snap_source, &worker.snap_src, snap_size, wasm_snapshot_import_read_cb,
                                     NULL);
    const SnapshotSource *snap_source = &worker.snap_source;
    if (snapshot_block_cache_init(&worker.snap_cache, &worker.snap_source, 0, 0) == 0) {
        worker.snap_cache_ready = 1;
        snap_source = &worker.snap_cache.source;
    }
    char *remap = NULL;
    if (run_spec_remap(spec, &remap)) return fail("no memory for --remap");
    WasmA64SessionRestoreHost *h = calloc(1, sizeof(*h));
    if (!h) {
        free(remap);
        return fail("no memory for session restore host");
    }
    h->leader = self;
    h->spec = spec;
    h->remap = remap;
    char err_msg[256] = {0};
    const KernelSnapshotSessionRestoreOps ops = {
        .prepare_member = wasm_a64_prepare_member_cb,
        .finish_member = wasm_a64_finish_member_cb,
    };
    int err = kernel_snapshot_session_restore(snap_source, &ops, h, err_msg, sizeof(err_msg));
    if (!err) {
        for (unsigned i = 0; i < h->restored_count && !worker.stdio.console; ++i) {
            if (!kernel_pty_attach_console(&worker.instance.instance, &h->procs[i]->files, &worker.stdio.console) &&
                worker.stdio.console) {
                // The page's terminal starts empty: its size, and SIGWINCH, so that the shell draws its
                // prompt again (kernel_pty_console_attached).
                (void)wasm_stdio_attached(&worker.stdio, spec->tty ? spec->tty_cols : 0, spec->tty ? spec->tty_rows : 0);
            }
        }
    }
    free(h);
    free(remap);
    if (err) {
        fprintf(stderr, "vmia-aarch64: restore failed (%d): %s\n", err, err_msg[0] ? err_msg : "error");
        return INSTANCE_FAILED;
    }
    return 0;
}

static const WasmImage *find_image(const char *name) {
    for (const WasmImage *image = images; image; image = image->next)
        if (!strcmp(image->name, name)) return image;
    return NULL;
}

static int fail(const char *message) {
    fprintf(stderr, "vmia-aarch64: %s\n", message);
    return INSTANCE_FAILED;
}

static const char *mount_file_systems(WasmA64Process *self) {
    const char *img_name = worker.spec->image ? worker.spec->image : worker.spec->root.host;
    const WasmImage *image = img_name ? find_image(img_name) : NULL;
    if (!image) return "no such image: the embedder registers it first (vmia_image)";
    if (image->bytes) {
        if (kernel_imagefs_init(&worker.image, image->bytes, image->size)) return "the image is not an ELFROOT pack";
        worker.image.hash_pack = wasm_image_sha256;
    } else {
        KernelImageSource src;
        kernel_image_block_cache_init(&worker.image_cache, (uint64_t)image->size, 1024u * 1024u,
                                      wasm_image_range_read_cb, NULL, &src);
        worker.image_lazy = 1;
        if (kernel_imagefs_open(&worker.image, &src)) return "the lazy image is not an ELFROOT pack";
    }
    worker.image.source_url = worker.spec->root_source;
    if (kernel_files_init(&self->kernel_files, &self->files, GUEST_AARCH64, NULL)) return "no memory for the files";
    const KernelMountPlan plan = {
        .root = {kernel_indexfs_ops_of(&worker.image.index), &worker.image.index, kernel_imagefs_root(&worker.image)},
        .upper = KERNEL_MOUNT_UPPER_TMPFS,
    };
    const KernelMountProcess process = {GUEST_AARCH64, &self->space.memory, &self->files, process_id, parent_process_id};
    const char *failed =
        kernel_mount_table_build(&worker.mounts, &plan, &self->kernel_files, &process, &worker.instance.instance);
    if (failed) return failed;
    worker.mounts.vfs.proc.cpu_features = worker.cpu_features;
    return NULL;
}

static const char *configure_egress(void) {
    const char *dns = worker.spec->dns;
    if (dns && kernel_dns_rules_file(dns)) return "--dns rules:FILE: this host has no files to read rules from";
    const char *message = kernel_egress_setup(&worker.egress, worker.spec->egress, dns,
                                              worker.instance.instance.dns_map, worker.instance.instance.dns_cache, 0,
                                              NULL, NULL);
    if (message) return message;
    worker.instance.instance.egress = kernel_egress_of(&worker.egress);
    return NULL;
}

static void a64_mux_motion(void *ctx, uint32_t win_id, double x, double y, uint32_t t) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_pointer_motion) cb->on_pointer_motion(cb->ctx, win_id, x, y, t);
}
static void a64_mux_button(void *ctx, uint32_t win_id, uint32_t btn, uint32_t pressed, uint32_t t) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_pointer_button) cb->on_pointer_button(cb->ctx, win_id, btn, pressed, t);
}
static void a64_mux_axis(void *ctx, uint32_t win_id, uint32_t axis, double val, uint32_t t) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_pointer_axis) cb->on_pointer_axis(cb->ctx, win_id, axis, val, t);
}
static void a64_mux_leave(void *ctx, uint32_t win_id) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_pointer_leave) cb->on_pointer_leave(cb->ctx, win_id);
}
static void a64_mux_key(void *ctx, uint32_t win_id, uint32_t key, uint32_t pressed,
                        uint32_t dep, uint32_t lat, uint32_t lck, uint32_t t) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_key) cb->on_key(cb->ctx, win_id, key, pressed, dep, lat, lck, t);
}
static void a64_mux_focus(void *ctx, uint32_t win_id, int focused) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_focus) cb->on_focus(cb->ctx, win_id, focused);
}
static void a64_mux_configure(void *ctx, uint32_t win_id, int32_t w, int32_t h, int max, int res) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_configure) cb->on_configure(cb->ctx, win_id, w, h, max, res);
}
static void a64_mux_close(void *ctx, uint32_t win_id) {
    (void)ctx;
    const HostDisplayCallbacks *cb = (win_id & X11_WIN_ID_FLAG) ? &worker.x11_cb : &worker.wl_cb;
    if (cb->on_close) cb->on_close(cb->ctx, win_id);
}

static const char *start_display(WasmA64Process *self, const char *gui) {
    static char why[160];
    RunGui settings = {.wayland = true}; // a restore's display: the compositor its snapshot has
    if (gui && run_gui_parse(gui, &settings, why, sizeof(why))) return why;
    if (settings.display[0]) return "--gui: this host has only the embedder's display";
    HostDisplayHal hal = wasm_display_hal();
    worker.display = display_gui_create(&settings, &worker.instance.instance, &self->kernel_files, &hal,
                                        debug_option("wayland") != NULL, why, sizeof(why));
    if (!worker.display) return why;
    display_gui_callbacks(worker.display, &worker.wl_cb);
    KernelFiles *names = &self->kernel_files;
    KernelPath path;
    if (!kernel_path_resolve(names, KERNEL_AT_FDCWD, "/tmp/.X11-unix", KERNEL_PATH_ENTRY, &path)) {
        (void)kernel_files_mkdir(&path, 01777, 0);
        kernel_path_release(&path);
    }
    int xerr = 0;
    X11Options xopt = {.debug = debug_option("x11") != NULL};
    worker.x11 = x11_kernel_create(&worker.instance.instance, names, "/tmp/.X11-unix/X0", &hal, &xopt, &xerr);
    if (worker.x11) x11_server_callbacks(x11_kernel_server(worker.x11), &worker.x11_cb);
    HostDisplayCallbacks mux = {
        .on_pointer_motion = a64_mux_motion,
        .on_pointer_button = a64_mux_button,
        .on_pointer_axis = a64_mux_axis,
        .on_pointer_leave = a64_mux_leave,
        .on_key = a64_mux_key,
        .on_focus = a64_mux_focus,
        .on_configure = a64_mux_configure,
        .on_close = a64_mux_close,
        .on_touch = worker.wl_cb.on_touch,
        .ctx = worker.wl_cb.ctx,
    };
    wasm_display_attach(&mux);
    return NULL;
}

static int dispatch_display(int64_t *deadline) {
    int moved = 0;
    if (worker.display) {
        int wl_moved = 0;
        int wait_ms = display_gui_dispatch(worker.display, &wl_moved);
        if (wait_ms >= 0) {
            int64_t due = kernel_clock_monotonic_ns() + (int64_t)wait_ms * 1000000;
            if (*deadline < 0 || due < *deadline) *deadline = due;
        }
        moved |= wl_moved;
    }
    if (worker.x11) {
        int x_moved = 0;
        int xwait = x11_kernel_dispatch(worker.x11, &x_moved);
        if (xwait >= 0) {
            int64_t due = kernel_clock_monotonic_ns() + (int64_t)xwait * 1000000;
            if (*deadline < 0 || due < *deadline) *deadline = due;
        }
        moved |= x_moved;
    }
    return moved;
}

int instance_start(const RunSpec *spec) {
    if (worker.started) return fail("an instance already ran in this module");
    worker.started = 1;
    worker.spec = spec;
    const char *aot_opt = debug_option("aot");
    if (aot_opt && !strcmp(aot_opt, "off")) worker.aot_off = 1;
    if (aot_opt && !strcmp(aot_opt, "stats")) worker.aot_stats = 1;
    if (wasm_aot_live_start(&worker.gcache, NULL, "vmia-aarch64")) return 2; // a command line not understood
    worker.gcache.wasm_flags |= IR_WASM_F_DETACHED;
    if (aot_opt && !strcmp(aot_opt, "check-loops")) worker.gcache.wasm_flags |= IR_WASM_F_LOOP_CHECK;
    linux_trace_set_mask(linux_trace_parse(run_spec_trace(spec)));
    if (kernel_identity_setup(spec->user, spec->allow_setuid ? "1" : NULL)) return fail("--user is not UID or UID:GID");

    GuestCpuBaseline baseline = GUEST_CPU_ARMV8;
    if (spec->cpu) {
        int parsed = guest_cpu_baseline_parse(GUEST_AARCH64, spec->cpu);
        if (parsed < 0) return fail("unsupported --cpu for aarch64");
        baseline = (GuestCpuBaseline)parsed;
    }
    const char *msg = guest_cpu_model_init(&worker.cpu, GUEST_AARCH64, baseline, NULL, NULL);
    if (msg) return fail(msg);
    guest_isa_policy_init(&worker.isa, &worker.cpu, &worker.cpu, &a64_isa_translator);
    worker.env = (AArch64CpuEnv){.cpu = &worker.cpu, .cntvct = read_cntvct, .cntfrq = UINT64_C(1000000000)};
    guest_cpu_auxv(&worker.cpu, &worker.cpu_aux);
    guest_cpu_features_text(&worker.cpu, worker.cpu_features, sizeof(worker.cpu_features));

    worker.shared = wasm_linear_fresh(sizeof(*worker.shared));
    if (!worker.shared) return fail("no memory for the instance");
    if (kernel_local_instance_init(&worker.instance, worker.shared, 1, &wasm_process_table_host, kernel_wake_host(),
                                   &worker.inprocess.set))
        return fail("cannot make the instance");
    worker.instance.processes.transfers = NULL;
    const char *egress_err = configure_egress();
    if (egress_err) return fail(egress_err);

    kernel_mutex_init(&worker.gone_lock);
    kernel_mutex_init(&worker.mt_lock);
    kernel_cond_init(&worker.mt_start_cond);
    kernel_sched_init(&worker.sched, &sched_host, run_slice, NULL);
    kernel_wake_use_sched(&worker.instance.wake, &worker.sched);
    if (ir_cache_init(&worker.cache, CACHE_BITS, CACHE_BUDGET)) return fail("no memory for the block cache");

    WasmA64Process *self = make_process();
    if (!self) return fail("no memory for the first process");
    if (debug_option("core-layout")) wasm_space_enable_64bit(&self->space);
    worker.first = self;
    if (kernel_signal_set_cpu(&self->process, &worker.cpu)) return fail("no signal frame layout");
    if (kernel_process_start(&self->main_thread.task, HOST_PROCESS, 1, NULL))
        return fail("cannot enter the process table");
    kernel_inprocess_init(&worker.inprocess, &self->process, &inprocess_ops, NULL, HOST_PROCESS);
    kernel_wake_set_receiver(&worker.instance.wake, kernel_process_set_relay, &worker.inprocess.set);

    guest_fd_table_init(&self->files);
    wasm_events_registry_init(&self->epolls, &self->files);
    const char *mount_err = mount_file_systems(self);
    if (mount_err) return fail(mount_err);
    if (spec->restore) {
        if (wasm_stdio_open(&worker.stdio, &self->files)) return fail("cannot make the standard streams");
        int rrc = restore_wasm_snapshot(self, spec);
        if (!rrc) {
            kernel_mutex_lock(&worker.mt_lock);
            atomic_store_explicit(&worker.mt_ready, 1, memory_order_release);
            kernel_cond_broadcast(&worker.mt_start_cond);
            kernel_mutex_unlock(&worker.mt_lock);
        }
        return rrc;
    }
    if (spec->tty ? wasm_stdio_open_console(&worker.stdio, &self->main_thread.task, &self->files, spec->tty_cols,
                                            spec->tty_rows)
                  : wasm_stdio_open(&worker.stdio, &self->files))
        return fail(spec->tty ? "cannot make the terminal" : "cannot make the standard streams");

    RunStrings environment;
    char *no_env[] = {NULL};
    if (run_spec_environment(spec, no_env, &environment)) return fail("no memory for the environment");
    if (spec->cwd && kernel_files_chdir(&self->kernel_files, spec->cwd)) {
        free(environment.items);
        return fail("-w is not a directory of the guest");
    }
    const char *path = spec->argv.count ? spec->argv.items[0] : NULL;
    if (!path) {
        free(environment.items);
        return fail("no program to run");
    }
    int error = kernel_exec_search(&self->kernel_files, path, spec->argv.count, (char *const *)spec->argv.items,
                                   environment.count, (char *const *)environment.items, &self->program.exec);
    free(environment.items);
    if (!error) error = kernel_program_prepare(&self->kernel_files, GUEST_AARCH64, &self->program);
    if (error) {
        fprintf(stderr, "vmia-aarch64: cannot run %s (err=%d)\n", path, error);
        return INSTANCE_FAILED;
    }
    kernel_process_show(&self->process, &self->program.exec);
    kernel_task_name_after(&self->main_thread.task, &self->program.exec);
    kernel_current = &self->main_thread.task;
    const char *disp_err = spec->gui ? start_display(self, spec->gui) : NULL;
    error = disp_err ? 0 : install_program(self, &self->main_thread);
    kernel_current = NULL;
    if (disp_err) return fail(disp_err);
    if (error) {
        fprintf(stderr, "vmia-aarch64: cannot load %s (err=%d)\n", path, error);
        return INSTANCE_FAILED;
    }
    show_program(self);
    self->live_threads = 1;
    kernel_task_link(&self->main_thread.task);
    kernel_sched_add(&worker.sched, &self->main_thread.sched, &self->main_thread.task);
    kernel_mutex_lock(&worker.mt_lock);
    atomic_store_explicit(&worker.mt_ready, 1, memory_order_release);
    kernel_cond_broadcast(&worker.mt_start_cond);
    kernel_mutex_unlock(&worker.mt_lock);
    return 0;
}

// ---- M:N Multi-Worker Exports (__wasm_atomics__ / vmia-aarch64-mt.wasm) ---------------------------

WASM_EXPORT("vmia_mt_set_workers")
void vmia_mt_set_workers(uint32_t count) {
    if (count < 1) count = 1;
    if (count > MAX_WASM_WORKERS) count = MAX_WASM_WORKERS;
    host_wasm_set_online_cpus((int)count);
}

// Where the pages the memory has now are counted (host/wasm/linear_memory.h), for JavaScript's views of it.
WASM_EXPORT("vmia_memory_pages_word")
uint32_t vmia_memory_pages_word(void) { return (uint32_t)(uintptr_t)wasm_linear_pages(); }

WASM_EXPORT("vmia_mt_alloc")
uint32_t vmia_mt_alloc(uint32_t size) {
    size_t aligned = ((size_t)size + 15u) & ~(size_t)15u;
    void *p = aligned_alloc(16, aligned ? aligned : 16);
    if (p) memset(p, 0, aligned ? aligned : 16);
    return (uint32_t)(uintptr_t)p;
}

WASM_EXPORT("vmia_mt_wake_word")
uint32_t vmia_mt_wake_word(void) {
#ifdef __wasm_atomics__
    return (uint32_t)(uintptr_t)&worker.sched.wakeup.seq;
#else
    return 0;
#endif
}

WASM_EXPORT("vmia_mt_request_sync")
void vmia_mt_request_sync(void) {
#ifdef __wasm_atomics__
    atomic_fetch_add_explicit(&worker.mt_aot_sync_gen, 1, memory_order_release);
#endif
}

WASM_EXPORT("vmia_mt_worker_step")
int vmia_mt_worker_step(uint32_t worker_id) {
#ifdef __wasm_atomics__
    if (worker_id == 0 || worker_id >= MAX_WASM_WORKERS) return 1;
    tls_worker_id = worker_id;
    if (atomic_load_explicit(&worker.finished, memory_order_acquire)) return 1;
    if (!atomic_load_explicit(&worker.mt_ready, memory_order_acquire)) return 2;
    if (!helper_ready(worker_id)) return 2;
    uint32_t sync0 = atomic_load_explicit(&worker.mt_aot_sync_gen, memory_order_acquire);
    for (int i = 0; i < 256; ++i) {
        if (atomic_load_explicit(&worker.finished, memory_order_acquire)) return 1;
        if (atomic_load_explicit(&worker.mt_aot_sync_gen, memory_order_acquire) != sync0) return 0;
        int64_t deadline = -1;
        int ran = kernel_sched_step_worker(&worker.sched, worker_id, &deadline);
        if (ran < 0) return 1;
        if (ran == 0) return 2;
    }
    return 0;
#else
    (void)worker_id;
    return 1;
#endif
}

WASM_EXPORT("vmia_mt_worker_run")
void vmia_mt_worker_run(uint32_t worker_id) {
#ifdef __wasm_atomics__
    if (worker_id == 0 || worker_id >= MAX_WASM_WORKERS) return;
    tls_worker_id = worker_id;
    kernel_mutex_lock(&worker.mt_lock);
    while (!atomic_load_explicit(&worker.mt_ready, memory_order_acquire) &&
           !atomic_load_explicit(&worker.finished, memory_order_acquire)) {
        kernel_cond_wait(&worker.mt_start_cond, &worker.mt_lock);
    }
    kernel_mutex_unlock(&worker.mt_lock);
    if (atomic_load_explicit(&worker.finished, memory_order_acquire)) return;
    // This loop cannot ask again: without its cache the worker ends, and the others run the threads.
    if (!helper_ready(worker_id)) return;
    kernel_sched_run_worker(&worker.sched, worker_id);
#else
    (void)worker_id;
#endif
}

int64_t instance_step(int64_t budget_ns, int *status) {
    int64_t until = kernel_clock_monotonic_ns() + budget_ns;
    for (;;) {
        int64_t deadline = -1;
        int done = atomic_load_explicit(&worker.finished, memory_order_acquire);
        int ran = done ? -1 : kernel_sched_step_worker(&worker.sched, 0, &deadline);
        wasm_memory_take_back();
        let_go();
        int moved = wasm_stdio_flush(&worker.stdio);
        done = atomic_load_explicit(&worker.finished, memory_order_acquire);
        if (!done && ran >= 0) moved |= dispatch_display(&deadline);
        if (done || ran < 0) {
            if (worker.aot_stats) {
                fprintf(stderr, "vmia-aarch64: aot_blocks=%llu interp_blocks=%llu calls=%llu accesses=%llu helpers=%llu modules=%llu compiled=%llu\n",
                        (unsigned long long)worker.aot_ran, (unsigned long long)worker.interpreted,
                        (unsigned long long)worker.aot_calls, (unsigned long long)worker.aot_accesses,
                        (unsigned long long)worker.aot_helpers, (unsigned long long)worker.aot_modules,
                        (unsigned long long)worker.aot_compiled);
            }
            wasm_stdio_flush(&worker.stdio);
            *status = done ? worker.status : 0;
            return INSTANCE_STEP_DONE;
        }
        if (ran == 0 && !moved && !sockets_moved()) {
            if (deadline < 0) return INSTANCE_STEP_WAIT;
            int64_t wait_ns = deadline - kernel_clock_monotonic_ns();
            if (wait_ns <= 0) return 0;
            struct timespec host_now;
            clock_gettime(CLOCK_MONOTONIC, &host_now);
            return (int64_t)host_now.tv_sec * INT64_C(1000000000) + host_now.tv_nsec + wait_ns;
        }
        if (kernel_clock_monotonic_ns() >= until) return 0;
    }
}
