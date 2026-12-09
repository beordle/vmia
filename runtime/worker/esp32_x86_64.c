// Linux x86-64 guest processes on ESP32-S3 (8 MiB Octal PSRAM), built on the shared
// no-MMU host layer (host/nommu/) and compact 4 KiB paged PSRAM memory (host/esp32/memory.h).

#include "worker/esp32_x86_64.h"

#include "abi/cpu_model.h"
#include "abi/guest_abi.h"
#include "abi/isa_policy.h"
#include "arch/ir/ir_cache.h"
#include "arch/x86_64/cpu_state.h"
#include "arch/x86_64/insn_isa.h"
#include "arch/x86_64/lift.h"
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
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/net/socket.h"
#include "core/sched/sched.h"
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
#include "core/task/vdso.h"
#include "core/task/vfork.h"
#include "core/snapshot/snapshot.h"
#include "core/tty/pty.h"
#include "host/esp32/http_source.h"
#include "host/esp32/memory.h"
#include "host/esp32/net_wait.h"
#include "host/nommu/events.h"
#include "host/nommu/guest_stdio.h"
#include "host/nommu/host_system.h"
#include "host/nommu/snapshot_lazy.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    HOST_PROCESS = 1,
    SLICE_BLOCKS = 64,
    CACHE_BITS = 11,                   // 2048 IR cache entries
    CACHE_BUDGET = 2 * 1024 * 1024,    // 2 MiB max IR cache in PSRAM
    ESP32_SNAP_HEAD_CAP = 64 * 1024,   // 64 KiB initial COS metadata read (avoids 1 MiB cold prefetch)
    ESP32_STACK_BYTES = 256 * 1024,
    USER_CS = 0x33,
    USER_SS = 0x2b,
    XSAVE_X87_SSE = 3,
    SIGSEGV_ = 11,
};

typedef struct Esp32Process Esp32Process;

typedef struct Esp32Thread {
    KernelSchedThread sched;
    WasmHostThread host;
    KernelTask task;
    Esp32Process *process;
    X86CpuState s;
    IrInterp interp;
    GuestContext regs;
    unsigned char xsave[576];
    GuestSyscall call;
    uint64_t clear_child_tid;
    int parked;
    int held;
    struct Esp32Thread *next_gone;
} Esp32Thread;

struct Esp32Process {
    KernelProcess process;
    Esp32Space space;
    GuestFdTable files;
    KernelFiles kernel_files;
    GuestSockets sockets;
    KernelFutexTable futexes;
    KernelProgram program;
    Esp32Thread main_thread;
    unsigned live_threads;
    int ended;
    int exit_code;
    _Atomic uint64_t generation;
    uint64_t serial;
    SnapshotLazy *peer_lazy;
    WasmSnapshotLazyHost peer_lazy_host;
    SnapshotLazyOps peer_lazy_ops;
};

static struct {
    KernelInstanceShared *shared;
    KernelLocalInstance instance;
    KernelMountTable mounts;
    KernelImageFs image;
    KernelSched sched;
    KernelInprocess inprocess;
    WasmStdio stdio;
    IrCache cache;
    Esp32HttpSource lazy_http;
    SnapshotSource lazy_source;
    WasmSnapshotLazyHost lazy_host;
    SnapshotLazyOps lazy_ops;
    SnapshotLazy lazy;
    SnapshotSequentialPrefetch lazy_prefetch_state;
    SnapshotPrefetchPolicy lazy_prefetch;
    int lazy_active;
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    GuestCpuAux cpu_aux;
    X86CpuEnv env;
    char cpu_features[512];
    Esp32Process *first;
    Esp32Thread *gone;
    uint64_t processes_made;
    uint64_t lift_ns;
    uint64_t blocks_run;
    VmiaEsp32InputRead input_read;
    void *input_ctx;
    int finished;
    int status;
} worker;

void vmia_esp32_set_input(VmiaEsp32InputRead read_cb, void *ctx) {
    worker.input_read = read_cb;
    worker.input_ctx = ctx;
}

static Esp32Process *process_of(KernelProcess *p) { return (Esp32Process *)p; }
static Esp32Thread *thread_of(KernelTask *task) {
    return (Esp32Thread *)((char *)task - offsetof(Esp32Thread, task));
}

static void finish(int status) {
    if (!worker.finished) {
        worker.finished = 1;
        worker.status = status;
    }
}

// ---- Code lifting & memory access ---------------------------------------------------------------

static size_t read_code(Esp32Process *self, uint64_t pc, unsigned char *out, size_t max) {
    size_t n = guest_memory_prefix(&self->space.memory, (GuestAddress){pc}, max, GUEST_EXEC);
    if (n) guest_memory_read(&self->space.memory, pc, out, n);
    return n;
}

static size_t fetch_code(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    return read_code(ctx, pc, out, max);
}

static int code_writable(void *ctx, uint64_t pc, size_t len) {
    const GuestMemory *memory = &((Esp32Process *)ctx)->space.memory;
    for (uint64_t at = pc & ~(uint64_t)(X86_LIFT_PAGE - 1); at < pc + len; at += X86_LIFT_PAGE) {
        size_t index;
        if (!mm_find_region(memory, at < pc ? pc : at, &index) ||
            (memory->regions[index].permissions & (GUEST_WRITE | GUEST_SHARED)))
            return 1;
    }
    return 0;
}

static void invalidate_code(void *backend, uint64_t start, size_t size) {
    (void)start;
    (void)size;
    atomic_fetch_add_explicit(&((Esp32Process *)backend)->generation, 1, memory_order_release);
}

static void no_op_hook(void *backend) { (void)backend; }

static const ExecHooks exec_hooks = {.invalidate = invalidate_code, .host_block = no_op_hook, .host_unblock = no_op_hook};

static int lift_block(void *ctx, IrBlock *b, uint64_t pc) {
    int64_t t0 = host_clock_monotonic_ns();
    uint64_t http0 = worker.lazy_http.read_ns;
    X86LiftSource source = {ctx, fetch_code};
    X86LiftOptions options = {.policy = &worker.isa, .superblock = 0};
    int r = x86_lift_block(b, pc, &source, &options) ? -1 : 0;
    uint64_t dt = (uint64_t)(host_clock_monotonic_ns() - t0);
    uint64_t http_dt = worker.lazy_http.read_ns - http0;
    worker.lift_ns += dt > http_dt ? dt - http_dt : 0;
    return r;
}

static const IrInterpCode *block_at(Esp32Process *self, uint64_t pc) {
    const IrCacheHost host = {self, &x86_ir_guest, fetch_code, NULL, lift_block, &self->generation, code_writable,
                              self->serial};
    return ir_cache_block(&worker.cache, &host, pc);
}

static int access_fault(const GuestMemory *memory, uint64_t addr, size_t size, unsigned need) {
    size_t allowed = guest_memory_prefix(memory, (GuestAddress){addr}, size, need);
    if (allowed == size) return 0;
    uint64_t at = addr + allowed;
    size_t index;
    const GuestRegion *region = at - memory->stack.start.value < memory->stack.size ? &memory->stack
                                : mm_find_region(memory, at, &index)                 ? &memory->regions[index]
                                                                                     : NULL;
    if (!region) return IR_FAULT_MAPERR;
    return (region->permissions & need) == need ? IR_FAULT_BUS : IR_FAULT_ACCERR;
}

static int memory_read(void *ctx, uint64_t addr, void *out, size_t size) {
    const GuestMemory *memory = &((Esp32Process *)ctx)->space.memory;
    int fault = access_fault(memory, addr, size, GUEST_READ);
    if (!fault) guest_memory_read(memory, addr, out, size);
    return fault;
}

static int memory_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    const GuestMemory *memory = &((Esp32Process *)ctx)->space.memory;
    int fault = access_fault(memory, addr, size, GUEST_WRITE);
    if (!fault) guest_memory_write(memory, addr, in, size);
    return fault;
}

static uint64_t read_tsc(void *ctx) {
    (void)ctx;
    return (uint64_t)kernel_clock_monotonic_ns();
}

// ---- Registers & thread lifecycle ---------------------------------------------------------------

static void save_regs(Esp32Thread *t) {
    t->regs = (GuestContext){.xsave = t->xsave, .xsave_size = sizeof t->xsave, .xsave_features = XSAVE_X87_SSE,
                             .cs = USER_CS, .ss = USER_SS};
    memset(t->xsave + 512, 0, 64);
    x86_cpu_state_save(&t->s, &t->regs);
}

static void load_regs(Esp32Thread *t) {
    uint64_t fs = t->s.fs_base, gs = t->s.gs_base;
    x86_cpu_state_load(&t->s, &t->regs);
    t->s.fs_base = fs;
    t->s.gs_base = gs;
}

static KernelInprocessChild child_of(Esp32Process *self) {
    return (KernelInprocessChild){.process = &self->process, .task = &self->main_thread.task, .files = &self->files,
                                  .kernel_files = &self->kernel_files, .host = self};
}

static KernelSliceEnd end_thread(Esp32Thread *t, int status) {
    KernelTask *task = &t->task;
    Esp32Process *self = t->process;
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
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
    t->next_gone = worker.gone;
    worker.gone = t;
    return KERNEL_SLICE_GONE;
}

static void let_go(void) {
    while (worker.gone) {
        Esp32Thread *t = worker.gone;
        worker.gone = t->next_gone;
        Esp32Process *self = t->process;
        ir_interp_destroy(&t->interp);
        kernel_task_release(&t->task);
        int last = self->ended && !self->live_threads;
        if (t != &self->main_thread) free(t);
        if (last && kernel_inprocess_ends_alone(&worker.inprocess, &self->process)) {
            KernelInprocessChild child = child_of(self);
            kernel_inprocess_end(&worker.inprocess, &child, self->exit_code);
        }
    }
}

// ---- Syscalls & scheduler slice -----------------------------------------------------------------

static void call_from_regs(Esp32Thread *t) {
    const uint64_t *g = t->s.gpr;
    t->call = (GuestSyscall){.number = g[X86_RAX], .args = {g[X86_RDI], g[X86_RSI], g[X86_RDX], g[10], g[8], g[9]},
                             .regs = &t->regs};
}

static int system_call(Esp32Thread *t) {
    KernelTask *task = &t->task;
    GuestSyscallResult result = linux_x86_64_syscall(task, &t->call);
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
    return -1;
}

static int safe_point(Esp32Thread *t, const int fault[2], uint64_t address) {
    KernelTask *task = &t->task;
    save_regs(t);
    if (!t->held) {
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        if (task->exiting) {
            kernel_lock_release(task);
            return end_thread(t, 0);
        }
        task->regs = &t->regs;
        if (fault) {
            t->regs.trapno = t->s.exit_info[3] & 0xffffffffu;
            t->regs.error = t->s.exit_info[3] >> 32;
            t->regs.cr2 = fault[0] == SIGSEGV_ || fault[0] == 7 ? address : 0;
            kernel_signal_fault(task, fault[0], fault[1], address);
        } else {
            kernel_signal_deliver(task);
        }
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

static KernelSliceEnd run_slice(void *context, KernelSchedThread *thread) {
    (void)context;
    Esp32Thread *t = (Esp32Thread *)thread;
    Esp32Process *self = t->process;
    kernel_current = &t->task;
    int64_t began = kernel_clock_monotonic_ns();
    int end = -1;
    if (t->parked) end = system_call(t);
    else if (t->held || wasm_host_kicked(&t->host) || t->task.exiting) end = safe_point(t, NULL, 0);
    // host/nommu/snapshot_lazy.c arms missing pages with GUEST_WINDOW_PAGE_LAZY (load[c]=store[c]=0),
    // keeping filled/hot chunks on the direct-table fast path even while cold chunks stay on COS.
    const IrMemory memory = {self, 0, 0, memory_read, memory_write, &self->space.paged.view};
    for (int blocks = 0; end < 0 && blocks < SLICE_BLOCKS && !worker.finished; ++blocks) {
        const IrInterpCode *code = block_at(self, t->s.rip);
        if (!code) {
            fprintf(stderr, "vmia-esp32: out of memory lifting block at %#llx\n", (unsigned long long)t->s.rip);
            finish(125);
            break;
        }
        IrExit exit;
        ++worker.blocks_run;
        int kind = ir_interp_exec(&t->interp, code, &t->s, &memory, &exit);
        if (kind == 0) kind = x86_cpu_exit(&t->s, &exit);
        if (kind == X86_EXIT_SYSCALL) {
            save_regs(t);
            call_from_regs(t);
            end = system_call(t);
        } else if (kind == X86_EXIT_TRAP) {
            int fault[2] = {(int)t->s.exit_info[0], (int32_t)t->s.exit_info[1]};
            end = safe_point(t, fault, t->s.exit_info[2]);
        } else if (kind < 0) {
            fprintf(stderr, "vmia-esp32: out of memory in interpreter\n");
            finish(125);
            break;
        }
        if (end < 0 && wasm_host_kicked(&t->host)) end = safe_point(t, NULL, 0);
    }
    if (end != KERNEL_SLICE_GONE) t->host.cpu_ns += (uint64_t)(kernel_clock_monotonic_ns() - began);
    kernel_current = NULL;
    return end < 0 ? KERNEL_SLICE_YIELD : (KernelSliceEnd)end;
}

// ---- Host callbacks -----------------------------------------------------------------------------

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

static void table_yield(void) {}
static int table_alive(void *ctx, int64_t host) { (void)ctx; (void)host; return 1; }
static int table_wait(void *ctx, KernelTask *task, _Atomic uint32_t *ev, uint32_t seen) {
    (void)ctx; (void)task; (void)ev; (void)seen;
    return -LINUX_EAGAIN;
}
static void table_notify(void *ctx, const KernelPidNotice *n) { (void)ctx; (void)n; }

static const KernelProcessTableHost table_host = {
    .yield = table_yield, .alive = table_alive, .wait = table_wait, .notify = table_notify,
};

static void sched_idle(void *ctx, const KernelSchedNative *n, size_t c, int64_t deadline) {
    (void)ctx;
    int64_t wait_us = 20000; // 20 ms default cap when no timer deadline
    if (deadline >= 0) {
        int64_t now = kernel_clock_monotonic_ns();
        if (deadline <= now) {
            wait_us = 0;
        } else {
            int64_t diff_us = (deadline - now + 999) / 1000;
            wait_us = diff_us > 50000 ? 50000 : diff_us;
        }
    }
    if (esp32_net_wait(n, c, wait_us) < 0 && wait_us > 0) usleep((useconds_t)wait_us);
}

static void pump_console_input(void) {
    if (!worker.input_read) return;
    unsigned char buf[128];
    size_t n = worker.input_read(worker.input_ctx, buf, sizeof(buf));
    if (n > 0) (void)wasm_stdio_push(&worker.stdio, buf, n);
}

static void run_sched_loop(void) {
    while (!worker.finished) {
        pump_console_input();
        int64_t deadline = -1;
        int ran = kernel_sched_step(&worker.sched, &deadline);
        let_go();
        wasm_stdio_flush(&worker.stdio);
        if (worker.finished || ran < 0) break;
        if (!ran) {
            size_t ncount = 0;
            const KernelSchedNative *natives = kernel_sched_natives(&worker.sched, &ncount);
            sched_idle(NULL, natives, ncount, deadline);
        }
    }
}

static const KernelSchedHost sched_host = {.caps = {0}, .idle = sched_idle};

static int64_t process_id(void) { return kernel_current ? kernel_current->process->pid : 1; }
static int64_t parent_process_id(void) {
    int32_t parent = kernel_ptable_parent(&worker.instance.processes, (int32_t)process_id());
    return parent < 0 ? 0 : parent;
}

// ---- Memory syscalls ----------------------------------------------------------------------------

static int64_t map_memfd(void *context, const uint64_t args[6], const MmSource *source) {
    MmSpace view = esp32_space_view(context);
    return mm_map(&view, args, source);
}

static int64_t map_shared(Esp32Process *self, const GuestFdResource *file, const uint64_t args[6]) {
    if (kernel_tmpfs_is_memfd(file)) return kernel_tmpfs_memfd_map(file, args, map_memfd, &self->space);
    if (!file->ops || !file->ops->memory_object) return -LINUX_ENODEV;
    int64_t handle;
    uint64_t end = args[5] > UINT64_MAX - args[1] ? UINT64_MAX : args[5] + args[1];
    uint64_t capacity, identity, at[6] = {args[0], args[1], args[2], args[3], args[4], args[5]};
    int error = file->ops->memory_object(file->metadata, end, &at[5], &handle, &capacity, &identity);
    if (error) return error;
    MmSource source = {.host_file = handle, .length = capacity, .object = kernel_object_tmpfs_key(identity)};
    return map_memfd(&self->space, at, &source);
}

static int64_t map_open_file(Esp32Process *self, const GuestFdResource *file, const uint64_t args[6]) {
    enum { MAP_TYPE = 0xf, MAP_PRIVATE = 2 };
    if ((args[3] & MAP_TYPE) != MAP_PRIVATE) return map_shared(self, file, args);
    MmSpace view = esp32_space_view(&self->space);
    const void *bytes;
    size_t size;
    if (!kernel_imagefs_contents(file, &bytes, &size)) {
        MmSource source = {.host_file = -1, .contents = bytes, .length = size, .lasting = 1};
        return mm_map(&view, args, &source);
    }
    if (!file->ops || !file->ops->pread || !file->ops->stat) return -LINUX_ENODEV;
    KernelStat status;
    int error = file->ops->stat(file->metadata, &status);
    if (error) return error;
    uint64_t length = status.size > 0 ? (uint64_t)status.size : 0;
    unsigned char *copy = malloc(length ? (size_t)length : 1);
    if (!copy) return -LINUX_ENOMEM;
    for (uint64_t done = 0; done < length;) {
        int64_t count = file->ops->pread(file->metadata, copy + done, (size_t)(length - done), (int64_t)done);
        if (count <= 0) {
            length = done;
            break;
        }
        done += (uint64_t)count;
    }
    MmSource source = {.host_file = -1, .contents = copy, .length = length};
    int64_t address = mm_map(&view, args, &source);
    free(copy);
    return address;
}

static int64_t mem_map(KernelTask *task, const uint64_t args[6]) {
    Esp32Process *self = process_of(task->process);
    enum { MAP_ANONYMOUS = 0x20 };
    MmSpace view = esp32_space_view(&self->space);
    if (args[3] & MAP_ANONYMOUS) return mm_map(&view, args, NULL);
    const GuestFdResource *file = guest_fd_get(&self->files, (int)(uint32_t)args[4]);
    return file ? map_open_file(self, file, args) : -LINUX_EBADF;
}

static int64_t map_file(KernelTask *task, const GuestFdResource *file, const uint64_t args[6]) {
    return map_open_file(process_of(task->process), file, args);
}

static int64_t mem_unmap(KernelTask *task, uint64_t addr, uint64_t len) {
    MmSpace view = esp32_space_view(&process_of(task->process)->space);
    return mm_unmap(&view, addr, len);
}

static int64_t mem_protect(KernelTask *task, uint64_t addr, uint64_t len, uint64_t prot) {
    MmSpace view = esp32_space_view(&process_of(task->process)->space);
    return mm_protect(&view, addr, len, prot);
}

static int64_t mem_remap(KernelTask *task, const uint64_t args[6]) {
    MmSpace view = esp32_space_view(&process_of(task->process)->space);
    return mm_remap(&view, args);
}

static int64_t mem_advise(KernelTask *task, uint64_t addr, uint64_t len, uint64_t advice) {
    MmSpace view = esp32_space_view(&process_of(task->process)->space);
    return mm_advise(&view, addr, len, advice);
}

static int64_t mem_mincore(KernelTask *task, uint64_t addr, uint64_t len, uint64_t vec) {
    MmSpace view = esp32_space_view(&process_of(task->process)->space);
    return mm_mincore(&view, addr, len, vec);
}

static int64_t mem_sync(KernelTask *task, uint64_t addr, uint64_t len, uint64_t flags) {
    MmSpace view = esp32_space_view(&process_of(task->process)->space);
    return mm_sync(&view, addr, len, flags);
}

static uint64_t mem_brk(KernelTask *task, uint64_t addr) {
    Esp32Process *self = process_of(task->process);
    MmSpace view = esp32_space_view(&self->space);
    return mm_brk(&view, self->space.brk_start, &self->space.brk, addr);
}

// ---- Program loading & process creation ---------------------------------------------------------

static int64_t install_vdso(Esp32Process *self) {
    size_t page = self->space.memory.page_size;
    int64_t address = esp32_space_reserve(&self->space, page);
    if (address < 0) return address;
    void *vdso = guest_memory_data(&self->space.memory, (uint64_t)address);
    if (guest_vdso_build(vdso, page, GUEST_X86_64, GUEST_VDSO_X86_SYSCALL)) return -LINUX_ENOMEM;
    MmSpace view = esp32_space_view(&self->space);
    int error = mm_protect(&view, (uint64_t)address, page, 1 | 4);
    return error ? error : address;
}

static int install_program(Esp32Process *self, Esp32Thread *t) {
    KernelProgram *program = &self->program;
    KernelExec *exec = &program->exec;
    int64_t stack = esp32_space_map_stack(&self->space, ESP32_STACK_BYTES);
    if (stack < 0) return (int)stack;
    KernelImageFile file = kernel_program_image(program);
    MmSpace layout = esp32_space_view(&self->space);
    int64_t bias = kernel_image_load(&layout, &worker.instance.instance, &file, &program->image, mm_program_hint(&layout), 0);
    if (bias < 0) return (int)bias;
    uint64_t entry = program->image.entry.value;
    uint64_t mask = self->space.memory.page_size - 1;
    GuestRegion last = program->image.regions[program->image.region_count - 1];
    self->space.brk_start = self->space.brk = (last.start.value + last.size + (uint64_t)bias + mask) & ~mask;
    GuestAddress interpreter_base = {0};
    if (program->image.interpreter) {
        KernelImageFile interpreter = kernel_program_interpreter_image(program);
        int64_t interp_bias = kernel_image_load(&layout, &worker.instance.instance, &interpreter, &program->interpreter, 0, 0);
        if (interp_bias < 0) return (int)interp_bias;
        entry = program->interpreter.entry.value;
        interpreter_base.value = (program->interpreter.regions[0].start.value & ~mask) + (uint64_t)interp_bias;
    }
    int64_t vdso = install_vdso(self);
    if (vdso < 0) return (int)vdso;
    unsigned char random[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    (void)host_random_bytes(random, sizeof random);
    GuestAddress sp;
    if (guest_initial_stack_in(&self->space.memory, &program->image, self->space.memory.stack,
                               self->space.memory.page_size, interpreter_base, (GuestAddress){(uint64_t)vdso},
                               &worker.cpu_aux, random, exec->path, exec->argc, exec->argv, exec->envc, exec->envp, &sp))
        return -LINUX_E2BIG;
    kernel_program_loaded(program);
    x86_cpu_state_init(&t->s, &worker.env);
    t->s.rip = entry;
    t->s.gpr[X86_RSP] = sp.value;
    return 0;
}

static int exec_replace(void *context, KernelTask *task, KernelProgram *program) {
    (void)context;
    Esp32Thread *t = thread_of(task);
    Esp32Process *self = t->process;
    esp32_space_reset(&self->space);
    t->clear_child_tid = 0;
    kernel_program_release(&self->program);
    self->program = *program;
    *program = (KernelProgram){0};
    int error = install_program(self, t);
    if (error) return error;
    if (self == worker.first) kernel_program_show(&worker.mounts.vfs, &self->program);
    t->s.fs_base = t->s.gs_base = 0;
    save_regs(t);
    *task->regs = t->regs;
    return 0;
}

static const KernelExecHost exec_host = {.replace = exec_replace};

static int64_t exec_program(KernelTask *task, const uint64_t args[6]) {
    Esp32Process *self = thread_of(task)->process;
    return kernel_execve(task, &self->kernel_files, &self->space.memory, args, &exec_host, NULL);
}

static const HostMem host_mem;
static const HostTask host_task;

static Esp32Process *make_process(void) {
    Esp32Process *self = calloc(1, sizeof(*self));
    if (!self) return NULL;
    if (esp32_space_init(&self->space)) {
        free(self);
        return NULL;
    }
    self->serial = ++worker.processes_made;
    self->space.memory.objects = worker.instance.instance.objects;
    exec_hooks_set(&self->space.memory, &exec_hooks, self);
    self->process = (KernelProcess){.machine = GUEST_X86_64, .abi = &guest_abi_x86_64,
                                    .host = wasm_host_system(&host_worker, &host_mem, &host_task),
                                    .memory = &self->space.memory, .files = &self->kernel_files,
                                    .sockets = &self->sockets, .instance = &worker.instance.instance,
                                    .sched = &worker.sched};
    kernel_locks_init(&self->process.locks);
    kernel_futex_init(&self->futexes);
    self->sockets = (GuestSockets){.memory = &self->space.memory, .files = &self->files,
                                   .kernel_files = &self->kernel_files, .unlock = kernel_block_begin_current,
                                   .lock = kernel_block_end_current};
    self->main_thread.process = self;
    self->main_thread.task = (KernelTask){.process = &self->process};
    ir_interp_init(&self->main_thread.interp);
    return self;
}

static void free_process(Esp32Process *self) {
    if (self->peer_lazy) {
        self->space.memory.lazy = NULL;
        snapshot_lazy_destroy(self->peer_lazy);
        free(self->peer_lazy);
        self->peer_lazy = NULL;
    }
    esp32_space_destroy(&self->space);
    kernel_program_release(&self->program);
    free(self);
}

static int process_new(void *ctx, KernelTask *creator, KernelInprocessChild *out) {
    (void)ctx;
    (void)creator;
    Esp32Process *child = make_process();
    if (!child) return -LINUX_ENOMEM;
    *out = child_of(child);
    return 0;
}

static MmSpace process_space(void *ctx, KernelProcess *process) {
    (void)ctx;
    return esp32_space_view(&process_of(process)->space);
}

static void space_forked(void *ctx, KernelInprocessChild *child, KernelProcess *parent) {
    (void)ctx;
    Esp32Process *self = child->host, *from = process_of(parent);
    self->space.brk_start = from->space.brk_start;
    self->space.brk = from->space.brk;
}

static int thread_fork(void *ctx, KernelTask *parent, KernelInprocessChild *child, const KernelCloneArgs *request) {
    (void)ctx;
    Esp32Thread *from = thread_of(parent), *first = &((Esp32Process *)child->host)->main_thread;
    first->s = from->s;
    first->s.gpr[X86_RAX] = 0;
    if (request->stack) first->s.gpr[X86_RSP] = request->stack;
    if (request->flags & KERNEL_CLONE_SETTLS) first->s.fs_base = request->tls;
    first->clear_child_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ? request->child_tid : 0;
    return 0;
}

static int load_program_cb(void *ctx, KernelInprocessChild *child, void *program) {
    (void)ctx;
    Esp32Process *self = child->host;
    self->program = *(KernelProgram *)program;
    return install_program(self, &self->main_thread);
}

static int64_t thread_start(void *ctx, KernelInprocessChild *child, int at_program) {
    (void)ctx;
    (void)at_program;
    Esp32Process *self = child->host;
    self->live_threads = 1;
    kernel_task_link(&self->main_thread.task);
    kernel_sched_add(&worker.sched, &self->main_thread.sched, &self->main_thread.task);
    return HOST_PROCESS;
}

static void process_release_cb(void *ctx, KernelInprocessChild *child) {
    (void)ctx;
    free_process(child->host);
}

static const KernelInprocessOps inprocess_ops = {
    .process_new = process_new, .space = process_space, .space_forked = space_forked, .thread_fork = thread_fork,
    .load = load_program_cb, .thread_start = thread_start, .process_release = process_release_cb,
};

static int64_t fork_process(KernelTask *task, const uint64_t args[6]) {
    KernelCloneArgs request = {.flags = args[0] & ~(uint64_t)(KERNEL_CLONE_VM | KERNEL_CLONE_VFORK),
                               .stack = args[1], .parent_tid = args[2], .child_tid = args[3], .tls = args[4]};
    if (!task->regs) return -LINUX_ENOSYS;
    save_regs(thread_of(task));
    return kernel_inprocess_fork(&worker.inprocess, task, &request, (int32_t)args[5]);
}

static int64_t clone_thread(KernelTask *task, const uint64_t args[6]) {
    Esp32Thread *parent = thread_of(task);
    Esp32Process *self = parent->process;
    KernelCloneArgs request = {.flags = args[0], .stack = args[1], .parent_tid = args[2], .child_tid = args[3],
                               .tls = args[4]};
    Esp32Thread *child = calloc(1, sizeof(*child));
    if (!child) return -LINUX_ENOMEM;
    child->process = self;
    ir_interp_init(&child->interp);
    kernel_task_clone(&child->task, task);
    child->task.tid = (int32_t)args[5];
    child->s = parent->s;
    child->s.gpr[X86_RAX] = 0;
    if (request.stack) child->s.gpr[X86_RSP] = request.stack;
    if (request.flags & KERNEL_CLONE_SETTLS) child->s.fs_base = request.tls;
    if (request.flags & KERNEL_CLONE_CHILD_CLEARTID) child->clear_child_tid = request.child_tid;
    ++self->live_threads;
    kernel_task_link(&child->task);
    kernel_sched_add(&worker.sched, &child->sched, &child->task);
    return HOST_PROCESS;
}

static int64_t task_arch_prctl(KernelTask *task, uint64_t code, uint64_t addr) {
    Esp32Thread *t = thread_of(task);
    enum { ARCH_SET_GS = 0x1001, ARCH_SET_FS = 0x1002, ARCH_GET_FS = 0x1003, ARCH_GET_GS = 0x1004 };
    if (code == ARCH_SET_FS) { t->s.fs_base = addr; return 0; }
    if (code == ARCH_SET_GS) { t->s.gs_base = addr; return 0; }
    if (code == ARCH_GET_FS) return guest_copy_out(&t->process->space.memory, addr, &t->s.fs_base, 8);
    if (code == ARCH_GET_GS) return guest_copy_out(&t->process->space.memory, addr, &t->s.gs_base, 8);
    return -LINUX_EINVAL;
}

static void task_thread_bases(KernelTask *task, int set, uint64_t bases[2]) {
    Esp32Thread *t = thread_of(task);
    if (set) t->s.fs_base = bases[0], t->s.gs_base = bases[1];
    else bases[0] = t->s.fs_base, bases[1] = t->s.gs_base;
}

static int64_t task_set_tid_address(KernelTask *task, uint64_t address) {
    thread_of(task)->clear_child_tid = address;
    return 0;
}

static int64_t task_futex(KernelTask *task, const uint64_t args[6]) {
    Esp32Process *self = thread_of(task)->process;
    return kernel_futex_op_tid(&self->futexes, &self->space.memory, args, NULL, (uint32_t)task->tid);
}

static const HostMem host_mem = {
    .map = mem_map, .unmap = mem_unmap, .protect = mem_protect, .remap = mem_remap, .advise = mem_advise,
    .mincore = mem_mincore, .sync = mem_sync, .brk = mem_brk, .map_file = map_file,
};
static const HostTask host_task = {
    .clone_thread = clone_thread, .fork = fork_process, .execve = exec_program, .futex = task_futex,
    .set_tid_address = task_set_tid_address, .arch_prctl = task_arch_prctl, .thread_bases = task_thread_bases,
};

// ---- Public entry point -------------------------------------------------------------------------

static int esp32_stdio_snapshot_restore_cb(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in,
                                           GuestFdResource *out) {
    (void)restore;
    KernelSnapshotHostStream stream;
    int err = kernel_snapshot_get_host_stream(in, version, &stream);
    if (err) return err;
    return wasm_stdio_restore_stream(&worker.stdio, stream.stream, stream.flags, out);
}

typedef struct {
    Esp32Process *process;
    KernelSnapshotRestoredThreads threads;
} Esp32RestoreCtx;

static int esp32_restore_thread_cb(KernelSnapshotRestore *restore, const KernelSnapshotThreadRecord *record,
                                   KernelTask **task_out) {
    Esp32RestoreCtx *ctx = restore->host;
    Esp32Process *self = ctx->process;
    Esp32Thread *t = ctx->threads.count == 0 ? &self->main_thread : calloc(1, sizeof(*t));
    if (!t) return -LINUX_ENOMEM;
    if (ctx->threads.count > 0) {
        t->process = self;
        t->task = (KernelTask){.process = &self->process};
        ir_interp_init(&t->interp);
    }
    t->s.fs_base = record->tls;
    t->s.gs_base = record->gs_base;
    t->clear_child_tid = record->clear_child_tid;
    if (kernel_snapshot_threads_add(&ctx->threads, t, record)) return -LINUX_ENOMEM;
    *task_out = &t->task;
    return 0;
}

typedef struct {
    Esp32Process *leader;
    int lazy;
    Esp32Process *procs[SNAPSHOT_SESSION_LIMIT];
    MmSpace spaces[SNAPSHOT_SESSION_LIMIT];
    Esp32RestoreCtx ctxs[SNAPSHOT_SESSION_LIMIT];
} Esp32SessionRestoreHost;

static const KernelSnapshotFileKind esp32_host_kinds[] = {
    {KERNEL_SNAPSHOT_FILE_HOST_STREAM, 0, esp32_stdio_snapshot_restore_cb, NULL},
};

static int esp32_prepare_member_cb(void *host, unsigned index, uint32_t pid, int is_leader,
                                   const SnapshotSource *parent_source, uint64_t member_offset,
                                   KernelSnapshotRestore *restore_out, char *err_msg, size_t err_cap) {
    (void)pid;
    (void)member_offset;
    Esp32SessionRestoreHost *h = host;
    Esp32Process *proc = is_leader ? h->leader : make_process();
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
    esp32_space_enable_64bit(&proc->space);

    SnapshotLazy *lazy = NULL;
    if (h->lazy) {
        if (is_leader) {
            wasm_snapshot_lazy_host_init(&worker.lazy_host, &proc->space.memory, &worker.lazy_ops);
            snapshot_lazy_init(&worker.lazy, &proc->space.memory, parent_source, &worker.lazy_ops,
                               &worker.lazy_host, 0);
            snapshot_prefetch_sequential_init(&worker.lazy_prefetch_state, UINT64_C(64) << 10, &worker.lazy_prefetch);
            snapshot_lazy_set_policies(&worker.lazy, &worker.lazy_prefetch, NULL);
            worker.lazy_active = 1;
            lazy = &worker.lazy;
        } else {
            SnapshotLazy *pl = calloc(1, sizeof(*pl));
            if (!pl) {
                kernel_process_fork_release(&proc->process, &proc->files, &proc->kernel_files);
                free_process(proc);
                snprintf(err_msg, err_cap, "no memory for peer lazy pager");
                return -LINUX_ENOMEM;
            }
            wasm_snapshot_lazy_host_init(&proc->peer_lazy_host, &proc->space.memory, &proc->peer_lazy_ops);
            snapshot_lazy_init(pl, &proc->space.memory, parent_source, &proc->peer_lazy_ops,
                               &proc->peer_lazy_host, 0);
            proc->peer_lazy = pl;
            lazy = pl;
        }
    }

    h->procs[index] = proc;
    h->spaces[index] = esp32_space_view(&proc->space);
    h->ctxs[index] = (Esp32RestoreCtx){.process = proc};
    *restore_out = (KernelSnapshotRestore){
        .process = &proc->process,
        .files = &proc->kernel_files,
        .memory = &h->spaces[index],
        .proc = &worker.mounts.vfs.proc,
        .host_cpu = &worker.cpu,
        .translator = &x86_isa_translator,
        .host_kinds = esp32_host_kinds,
        .host_kind_count = 1,
        .remap = "/,/tmp",
        .thread = esp32_restore_thread_cb,
        .host = &h->ctxs[index],
        .lazy = lazy,
        .head_read_cap = ESP32_SNAP_HEAD_CAP,
    };
    return 0;
}

static int esp32_finish_member_cb(void *host, unsigned index, uint32_t pid, int is_leader,
                                  KernelSnapshotRestore *restore, char *err_msg, size_t err_cap) {
    (void)pid;
    Esp32SessionRestoreHost *h = host;
    Esp32Process *proc = h->procs[index];
    Esp32RestoreCtx *ctx = &h->ctxs[index];
    if (!ctx->threads.count) {
        snprintf(err_msg, err_cap, "snapshot member has no thread");
        return -LINUX_EINVAL;
    }
    if (is_leader) {
        worker.cpu = restore->cpu;
        guest_isa_policy_init(&worker.isa, &worker.cpu, &worker.cpu, &x86_isa_translator);
    }
    proc->space.brk_start = restore->brk_start;
    proc->space.brk = restore->brk;
    kernel_signal_set_cpu(&proc->process, &worker.cpu);

    for (size_t i = 0; i < ctx->threads.count; ++i) {
        Esp32Thread *t = ctx->threads.threads[i].thread;
        int dec_err = x86_cpu_state_restore(&t->s, &t->regs, t->xsave, &worker.env, &guest_abi_x86_64,
                                            ctx->threads.threads[i].regs, ctx->threads.threads[i].regs_size,
                                            t->s.fs_base, ctx->threads.threads[i].gs_base);
        if (dec_err) {
            kernel_snapshot_threads_release(&ctx->threads);
            snprintf(err_msg, err_cap, "x86_cpu_state_restore failed (%d)", dec_err);
            return dec_err;
        }
        proc->live_threads++;
        kernel_task_link(&t->task);
        kernel_sched_add(&worker.sched, &t->sched, &t->task);
    }
    kernel_snapshot_threads_release(&ctx->threads);
    if (!is_leader) {
        kernel_process_set_add(&worker.inprocess.set, &proc->process);
        (void)kernel_ptable_set_host(worker.instance.instance.processes, proc->process.pid, HOST_PROCESS, 0);
    }
    return 0;
}

int vmia_esp32_restore_url(const void *rootfs_pack, size_t rootfs_size, const char *snapshot_url, int lazy) {
    VmiaEsp32InputRead saved_input = worker.input_read;
    void *saved_ctx = worker.input_ctx;
    memset(&worker, 0, sizeof(worker));
    worker.input_read = saved_input;
    worker.input_ctx = saved_ctx;
    kernel_clock_set_offset_ns(0);
    if (!rootfs_pack || !rootfs_size || !snapshot_url) return 125;

    int64_t t_start = host_clock_monotonic_ns();
    // Probe COS URL first before allocating 1.6 MiB KernelInstanceShared, so fallback costs 0 RAM.
    if (esp32_http_source_init(&worker.lazy_source, &worker.lazy_http, snapshot_url) < 0) {
        fprintf(stderr, "vmia-esp32: http open failed: %s\n", worker.lazy_http.last_error);
        return 125;
    }
    int64_t t_probe = host_clock_monotonic_ns();

    const char *msg = guest_cpu_model_init(&worker.cpu, GUEST_X86_64, GUEST_CPU_X86_64_V2, NULL, NULL);
    if (msg) { fprintf(stderr, "vmia-esp32: cpu: %s\n", msg); return 125; }
    guest_isa_policy_init(&worker.isa, &worker.cpu, &worker.cpu, &x86_isa_translator);
    worker.env = (X86CpuEnv){.cpu = &worker.cpu, .tsc = read_tsc};
    guest_cpu_auxv(&worker.cpu, &worker.cpu_aux);
    guest_cpu_features_text(&worker.cpu, worker.cpu_features, sizeof(worker.cpu_features));

    worker.shared = calloc(1, sizeof(*worker.shared));
    if (!worker.shared) { fprintf(stderr, "vmia-esp32: no memory for instance\n"); return 125; }
    if (kernel_local_instance_init(&worker.instance, worker.shared, 1, &table_host, kernel_wake_host(), NULL))
        return 125;
    kernel_sched_init(&worker.sched, &sched_host, run_slice, NULL);
    kernel_wake_use_sched(&worker.instance.wake, &worker.sched);
    if (ir_cache_init(&worker.cache, CACHE_BITS, CACHE_BUDGET)) return 125;

    Esp32Process *self = make_process();
    if (!self) return 125;
    esp32_space_enable_64bit(&self->space);
    worker.first = self;
    if (kernel_signal_set_cpu(&self->process, &worker.cpu) ||
        kernel_process_start(&self->main_thread.task, HOST_PROCESS, 1, NULL))
        return 125;
    kernel_inprocess_init(&worker.inprocess, &self->process, &inprocess_ops, NULL, HOST_PROCESS);
    kernel_wake_set_receiver(&worker.instance.wake, kernel_process_set_relay, &worker.inprocess.set);

    guest_fd_table_init(&self->files);
    if (kernel_imagefs_init(&worker.image, rootfs_pack, rootfs_size)) return 125;
    if (kernel_files_init(&self->kernel_files, &self->files, GUEST_X86_64, NULL)) return 125;
    const KernelMountPlan plan = {
        .root = {kernel_indexfs_ops_of(&worker.image.index), &worker.image.index, kernel_imagefs_root(&worker.image)},
        .upper = KERNEL_MOUNT_UPPER_TMPFS,
    };
    const KernelMountProcess mproc = {GUEST_X86_64, &self->space.memory, &self->files, process_id, parent_process_id};
    const char *merr = kernel_mount_table_build(&worker.mounts, &plan, &self->kernel_files, &mproc, &worker.instance.instance);
    if (merr) { fprintf(stderr, "vmia-esp32: mount: %s\n", merr); return 125; }
    worker.mounts.vfs.proc.cpu_features = worker.cpu_features;
    if (wasm_stdio_open(&worker.stdio, &self->files)) return 125;

    Esp32SessionRestoreHost *sh = calloc(1, sizeof(*sh));
    if (!sh) return 125;
    sh->leader = self;
    sh->lazy = lazy;
    char err_msg[256] = {0};
    const KernelSnapshotSessionRestoreOps sops = {
        .prepare_member = esp32_prepare_member_cb,
        .finish_member = esp32_finish_member_cb,
    };

    int64_t t_init = host_clock_monotonic_ns();
    int err = kernel_snapshot_session_restore(&worker.lazy_source, &sops, sh, err_msg, sizeof(err_msg));
    if (!err && !worker.stdio.console)
        (void)kernel_pty_attach_console(&worker.instance.instance, &self->files, &worker.stdio.console);
    free(sh);
    if (err) {
        fprintf(stderr, "vmia-esp32: restore failed (%d): %s\n", err, err_msg[0] ? err_msg : "error");
        return 125;
    }
    int64_t t_restore = host_clock_monotonic_ns();
    uint64_t http_restore_ns = worker.lazy_http.read_ns;
    uint32_t http_restore_reqs = worker.lazy_http.range_requests;
    uint64_t http_restore_bytes = worker.lazy_http.bytes_read;

    int64_t t_run0 = host_clock_monotonic_ns();
    run_sched_loop();
    int64_t t_end = host_clock_monotonic_ns();
    wasm_stdio_flush(&worker.stdio);
    esp32_http_source_close(&worker.lazy_http);
    uint64_t http_fault_ns = worker.lazy_http.read_ns - http_restore_ns;
    uint32_t http_fault_reqs = worker.lazy_http.range_requests - http_restore_reqs;
    uint64_t http_fault_bytes = worker.lazy_http.bytes_read - http_restore_bytes;
    int64_t run_ms = (t_end - t_run0) / 1000000;
    int64_t lift_ms = (int64_t)(worker.lift_ns / 1000000);
    int64_t fault_http_ms = (int64_t)(http_fault_ns / 1000000);
    int64_t pure_exec_ms = run_ms - lift_ms - fault_http_ms;
    printf("[vmia-esp32] profile: probe=%lldms init=%lldms restore=%lldms(http=%lldms reqs=%u bytes=%lluB) "
           "run=%lldms[fault_http=%lldms(%u reqs,%lluB) lift=%lldms(%llu lifts) exec=%lldms(%llu blocks)]\n",
           (long long)((t_probe - t_start) / 1000000),
           (long long)((t_init - t_probe) / 1000000),
           (long long)((t_restore - t_init) / 1000000),
           (long long)(http_restore_ns / 1000000),
           (unsigned)http_restore_reqs,
           (unsigned long long)http_restore_bytes,
           (long long)run_ms,
           (long long)fault_http_ms,
           (unsigned)http_fault_reqs,
           (unsigned long long)http_fault_bytes,
           (long long)lift_ms,
           (unsigned long long)worker.cache.lifts,
           (long long)pure_exec_ms,
           (unsigned long long)worker.blocks_run);
    printf("[vmia-esp32] ir-cache: lifts=%llu changed=%llu aged=%llu epoch=%u bytes=%zuB/%zuB gen=%llu\n",
           (unsigned long long)worker.cache.lifts,
           (unsigned long long)worker.cache.changed,
           (unsigned long long)worker.cache.aged,
           (unsigned)worker.cache.epoch,
           worker.cache.bytes,
           worker.cache.budget,
           (unsigned long long)atomic_load_explicit(&self->generation, memory_order_relaxed));
    printf("[vmia-esp32] cos-lazy stats: snap=%lluB range_reqs=%u bytes_read=%lluB\n",
           (unsigned long long)worker.lazy_http.total_size,
           (unsigned)worker.lazy_http.range_requests,
           (unsigned long long)worker.lazy_http.bytes_read);
    fflush(stdout);
    return worker.status;
}

static int vmia_esp32_run_internal(const void *rootfs_pack, size_t rootfs_size, int argc, const char *const *argv,
                                   int tty, unsigned cols, unsigned rows, VmiaEsp32InputRead input_read,
                                   void *input_ctx) {
    memset(&worker, 0, sizeof(worker));
    worker.input_read = input_read;
    worker.input_ctx = input_ctx;
    kernel_clock_set_offset_ns(0);
    if (!rootfs_pack || !rootfs_size || argc <= 0 || !argv || !argv[0]) return 125;

    const char *msg = guest_cpu_model_init(&worker.cpu, GUEST_X86_64, GUEST_CPU_X86_64_V2, NULL, NULL);
    if (msg) { fprintf(stderr, "vmia-esp32: cpu: %s\n", msg); return 125; }
    guest_isa_policy_init(&worker.isa, &worker.cpu, &worker.cpu, &x86_isa_translator);
    worker.env = (X86CpuEnv){.cpu = &worker.cpu, .tsc = read_tsc};
    guest_cpu_auxv(&worker.cpu, &worker.cpu_aux);
    guest_cpu_features_text(&worker.cpu, worker.cpu_features, sizeof(worker.cpu_features));

    worker.shared = calloc(1, sizeof(*worker.shared));
    if (!worker.shared) { fprintf(stderr, "vmia-esp32: no memory for instance (%zu bytes)\n", sizeof(*worker.shared)); return 125; }
    if (kernel_local_instance_init(&worker.instance, worker.shared, 1, &table_host, kernel_wake_host(), NULL)) {
        fprintf(stderr, "vmia-esp32: instance init failed\n");
        return 125;
    }
    kernel_sched_init(&worker.sched, &sched_host, run_slice, NULL);
    kernel_wake_use_sched(&worker.instance.wake, &worker.sched);
    if (ir_cache_init(&worker.cache, CACHE_BITS, CACHE_BUDGET)) {
        fprintf(stderr, "vmia-esp32: ir_cache init failed\n");
        return 125;
    }

    Esp32Process *self = make_process();
    if (!self) { fprintf(stderr, "vmia-esp32: no memory for first process\n"); return 125; }
    worker.first = self;
    if (kernel_signal_set_cpu(&self->process, &worker.cpu) ||
        kernel_process_start(&self->main_thread.task, HOST_PROCESS, 1, NULL)) {
        fprintf(stderr, "vmia-esp32: process start failed\n");
        return 125;
    }
    kernel_inprocess_init(&worker.inprocess, &self->process, &inprocess_ops, NULL, HOST_PROCESS);
    kernel_wake_set_receiver(&worker.instance.wake, kernel_process_set_relay, &worker.inprocess.set);

    guest_fd_table_init(&self->files);
    if (kernel_imagefs_init(&worker.image, rootfs_pack, rootfs_size)) {
        fprintf(stderr, "vmia-esp32: invalid ELFROOT3 pack\n");
        return 125;
    }
    if (kernel_files_init(&self->kernel_files, &self->files, GUEST_X86_64, NULL)) {
        fprintf(stderr, "vmia-esp32: files init failed\n");
        return 125;
    }
    const KernelMountPlan plan = {
        .root = {kernel_indexfs_ops_of(&worker.image.index), &worker.image.index, kernel_imagefs_root(&worker.image)},
        .upper = KERNEL_MOUNT_UPPER_TMPFS,
    };
    const KernelMountProcess mproc = {GUEST_X86_64, &self->space.memory, &self->files, process_id, parent_process_id};
    const char *merr = kernel_mount_table_build(&worker.mounts, &plan, &self->kernel_files, &mproc, &worker.instance.instance);
    if (merr) { fprintf(stderr, "vmia-esp32: mount: %s\n", merr); return 125; }
    worker.mounts.vfs.proc.cpu_features = worker.cpu_features;

    if (tty ? wasm_stdio_open_console(&worker.stdio, &self->main_thread.task, &self->files, cols, rows)
            : wasm_stdio_open(&worker.stdio, &self->files)) {
        fprintf(stderr, "vmia-esp32: stdio init failed\n");
        return 125;
    }

    static char *const default_env[] = {
        "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        "HOME=/root",
        "TERM=xterm-256color",
        NULL,
    };
    int error = kernel_exec_search(&self->kernel_files, argv[0], (size_t)argc, (char *const *)argv, 3, default_env,
                                   &self->program.exec);
    if (!error) error = kernel_program_prepare(&self->kernel_files, GUEST_X86_64, &self->program);
    if (error) { fprintf(stderr, "vmia-esp32: exec prepare %s failed (%d)\n", argv[0], error); return 125; }

    kernel_process_show(&self->process, &self->program.exec);
    kernel_task_name_after(&self->main_thread.task, &self->program.exec);
    kernel_current = &self->main_thread.task;
    error = install_program(self, &self->main_thread);
    kernel_current = NULL;
    if (error) { fprintf(stderr, "vmia-esp32: load %s failed (%d)\n", argv[0], error); return 125; }
    kernel_program_show(&worker.mounts.vfs, &self->program);

    self->live_threads = 1;
    kernel_task_link(&self->main_thread.task);
    kernel_sched_add(&worker.sched, &self->main_thread.sched, &self->main_thread.task);

    run_sched_loop();
    wasm_stdio_flush(&worker.stdio);
    return worker.status;
}

int vmia_esp32_run(const void *rootfs_pack, size_t rootfs_size, int argc, const char *const *argv) {
    return vmia_esp32_run_internal(rootfs_pack, rootfs_size, argc, argv, 0, 0, 0, NULL, NULL);
}

int vmia_esp32_run_console(const void *rootfs_pack, size_t rootfs_size, int argc, const char *const *argv,
                           unsigned cols, unsigned rows, VmiaEsp32InputRead input_read, void *input_ctx) {
    return vmia_esp32_run_internal(rootfs_pack, rootfs_size, argc, argv, 1, cols, rows, input_read, input_ctx);
}
