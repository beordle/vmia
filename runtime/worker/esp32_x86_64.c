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
#include "core/snapshot/device.h"
#include "core/snapshot/snapshot.h"
#include "core/tty/pty.h"
#include "host/esp32/http_source.h"
#include "host/esp32/memory.h"
#include "host/esp32/net_wait.h"
#include "host/esp32/swap.h"
#include "host/nommu/events.h"
#include "host/nommu/guest_stdio.h"
#include "host/nommu/map_file.h"
#include "host/nommu/mem_ops.h"
#include "worker/nommu_x86_64.h"
#include "host/nommu/host_system.h"
#include "host/nommu/snapshot_lazy.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif

enum {
    HOST_PROCESS = 1,
    SLICE_BLOCKS = 64,
    CACHE_BITS = 11,                   // 2048 IR cache entries
    CACHE_BUDGET = 1536 * 1024,        // 1.5 MiB max IR cache in PSRAM (leaves headroom for swap/TLS/snap)
    ESP32_RECLAIM_SOFT_CHUNKS = 384,   // 1.5 MiB active guest RAM soft cap before ZRAM/Flash eviction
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
    Esp32Swap swap;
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
    char snap_out_url[384];
    char snap_out_trigger[128];
    char snap_out_tail[256];
    size_t snap_out_tail_len;
    int snap_requested;
    int snap_done;
    int finished;
    int status;
} worker;

void vmia_esp32_set_input(VmiaEsp32InputRead read_cb, void *ctx) {
    worker.input_read = read_cb;
    worker.input_ctx = ctx;
}

void vmia_esp32_set_snapshot_out(const char *put_url, const char *trigger) {
    if (put_url && put_url[0]) snprintf(worker.snap_out_url, sizeof(worker.snap_out_url), "%s", put_url);
    else worker.snap_out_url[0] = '\0';
    if (trigger && trigger[0]) snprintf(worker.snap_out_trigger, sizeof(worker.snap_out_trigger), "%s", trigger);
    else worker.snap_out_trigger[0] = '\0';
    worker.snap_out_tail_len = 0;
    worker.snap_requested = 0;
    worker.snap_done = 0;
}

void vmia_esp32_request_snapshot(const char *put_url) {
    if (put_url && put_url[0]) snprintf(worker.snap_out_url, sizeof(worker.snap_out_url), "%s", put_url);
    if (worker.snap_out_url[0]) worker.snap_requested = 1;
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

static size_t fetch_code(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    return nommu_x86_read_code(&((Esp32Process *)ctx)->space.memory, pc, out, max);
}

static int code_writable(void *ctx, uint64_t pc, size_t len) {
    return nommu_x86_code_writable(&((Esp32Process *)ctx)->space.memory, pc, len);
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
                              self->serial, NULL};
    return ir_cache_block(&worker.cache, &host, pc);
}

static int memory_read(void *ctx, uint64_t addr, void *out, size_t size) {
    return nommu_x86_memory_read(&((Esp32Process *)ctx)->space.memory, addr, out, size);
}

static int memory_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    return nommu_x86_memory_write(&((Esp32Process *)ctx)->space.memory, addr, in, size);
}

static uint64_t read_tsc(void *ctx) {
    (void)ctx;
    return (uint64_t)kernel_clock_monotonic_ns();
}

// ---- Registers & thread lifecycle ---------------------------------------------------------------

static void save_regs(Esp32Thread *t) { nommu_x86_save_regs(&t->s, t->xsave, sizeof t->xsave, &t->regs); }
static void load_regs(Esp32Thread *t) { nommu_x86_load_regs(&t->s, &t->regs); }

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

static void call_from_regs(Esp32Thread *t) { nommu_x86_call_from_regs(&t->s, &t->regs, &t->call); }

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
    return kernel_task_take_yield(task) ? KERNEL_SLICE_YIELD : -1;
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
        esp32_swap_set_pins(&self->swap, t->s.rip, t->s.gpr[X86_RSP]);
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
            if (x86_cpu_fetch_faulted(&t->s)) x86_cpu_fetch_fault(&t->s, guest_memory_access_at(&self->space.memory, t->s.exit_info[2]));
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

static size_t esp32_worker_reclaim(void *ctx, size_t target_chunks) {
    (void)ctx;
    size_t freed = 0;
    if (worker.first) freed += esp32_swap_reclaim(&worker.first->swap, target_chunks);
    for (KernelProcess *kp = worker.inprocess.set.first; kp && freed < target_chunks; kp = kp->set_next) {
        if (worker.first && kp == &worker.first->process) continue;
        freed += esp32_swap_reclaim(&process_of(kp)->swap, target_chunks - freed);
    }
    return freed;
}

static void on_guest_output(void *ctx, int stream, const char *data, size_t size) {
    (void)ctx;
    if (stream != 1 || !worker.snap_out_url[0] || !worker.snap_out_trigger[0] || worker.snap_done || worker.snap_requested)
        return;
    size_t tlen = strlen(worker.snap_out_trigger);
    for (size_t i = 0; i < size; ++i) {
        if (worker.snap_out_tail_len + 1 >= sizeof(worker.snap_out_tail)) {
            size_t keep = tlen < sizeof(worker.snap_out_tail) / 2 ? tlen : sizeof(worker.snap_out_tail) / 2;
            memmove(worker.snap_out_tail, worker.snap_out_tail + worker.snap_out_tail_len - keep, keep);
            worker.snap_out_tail_len = keep;
        }
        worker.snap_out_tail[worker.snap_out_tail_len++] = data[i];
        worker.snap_out_tail[worker.snap_out_tail_len] = '\0';
        if (worker.snap_out_tail_len >= tlen && strstr(worker.snap_out_tail, worker.snap_out_trigger)) {
            worker.snap_requested = 1;
            break;
        }
    }
}

enum { ESP32_SNAP_SLAB_BYTES = 32768 };

typedef struct {
    Esp32HttpSlab *head;
    Esp32HttpSlab *tail;
    size_t total;
} Esp32SlabBuf;

static void esp32_slab_buf_free(Esp32SlabBuf *b) {
    Esp32HttpSlab *s = b->head;
    while (s) {
        Esp32HttpSlab *next = s->next;
        free(s);
        s = next;
    }
    b->head = b->tail = NULL;
    b->total = 0;
}

static int esp32_slab_collect(void *context, const void *data, size_t size) {
    Esp32SlabBuf *b = context;
    const unsigned char *p = data;
    while (size > 0) {
        if (!b->tail || b->tail->len == ESP32_SNAP_SLAB_BYTES) {
            Esp32HttpSlab *s = malloc(sizeof(*s) + ESP32_SNAP_SLAB_BYTES);
            if (!s) {
                esp32_worker_reclaim(NULL, 64);
                s = malloc(sizeof(*s) + ESP32_SNAP_SLAB_BYTES);
                if (!s) {
                    fprintf(stderr, "vmia-esp32: slab alloc failed at total=%zu\n", b->total);
                    return -LINUX_ENOMEM;
                }
            }
            s->next = NULL;
            s->len = 0;
            if (b->tail) b->tail->next = s;
            else b->head = s;
            b->tail = s;
        }
        size_t room = ESP32_SNAP_SLAB_BYTES - b->tail->len;
        size_t take = size < room ? size : room;
        memcpy(b->tail->data + b->tail->len, p, take);
        b->tail->len += take;
        b->total += take;
        p += take;
        size -= take;
    }
    return 0;
}

static int esp32_snapshot_collect(void *context, const void *data, size_t size) {
    SnapshotBuffer *buf = context;
    if (!size) return 0;
    if (buf->size + size > buf->capacity) {
        size_t need = buf->size + size;
        size_t next = (need + 65535u) & ~(size_t)65535u;
        unsigned char *grown = realloc(buf->data, next);
        if (!grown) {
            esp32_worker_reclaim(NULL, 256);
            grown = realloc(buf->data, next);
            if (!grown) {
                fprintf(stderr, "vmia-esp32: snapshot_collect realloc(%zu) failed (size=%zu)\n", next, buf->size);
                return -LINUX_ENOMEM;
            }
        }
        buf->data = grown;
        buf->capacity = next;
    }
    memcpy(buf->data + buf->size, data, size);
    buf->size += size;
    return 0;
}

static uint64_t esp32_snapshot_description_key(const GuestFdResource *file) {
    KernelObjectId id;
    if (kernel_shared_fifo_file_id(file, &id)) return ((uint64_t)id.generation << 32) | id.index;
    if (kernel_event_file_id(file, &id)) return ((uint64_t)id.generation << 32) | id.index;
    if (kernel_tmpfs_share_file(file, NULL, 0, &id) > 0) return ((uint64_t)id.generation << 32) | id.index;
    return (uint64_t)(uintptr_t)file->metadata;
}

static uint32_t esp32_all_hot_tier(void *ctx, uint64_t address, const GuestRegion *region) {
    (void)ctx; (void)address; (void)region;
    return 0; // stream all LZ4-compressed blocks directly into 32 KiB slabs (0 bytes in cold_buf)
}

static int save_one_esp32_process_write(Esp32Process *self, SnapshotMemberRole role,
                                        uint64_t (*desc_key)(const GuestFdResource *),
                                        int (*write_fn)(void *, const void *, size_t), void *write_ctx,
                                        char *err_msg, size_t err_cap) {
    if (snapshot_lazy_active(self->space.memory.lazy)) {
        if (snapshot_lazy_drain(self->space.memory.lazy) < 0) {
            snprintf(err_msg, err_cap, "cannot drain lazy memory of pid %d", (int)self->process.pid);
            return -LINUX_EIO;
        }
        if (self->space.memory.lazy == &worker.lazy) {
            self->space.memory.lazy = NULL;
            snapshot_lazy_destroy(&worker.lazy);
            worker.lazy_active = 0;
        }
    }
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
        Esp32Thread *t = thread_of(tk);
        save_regs(t);
        if (t->parked) kernel_snapshot_prepare_parked(tk, self->process.abi, &t->regs, t->call.number);
        threads[idx++] = (KernelSnapshotThread){
            .task = tk,
            .regs = &t->regs,
            .tls = t->s.fs_base,
            .gs_base = t->s.gs_base,
            .clear_child_tid = t->clear_child_tid,
        };
    }
    SnapshotHeatPolicy esp32_heat = {.tier = esp32_all_hot_tier};
    MmSpace mm = esp32_space_view(&self->space);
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
        .compress_blocks = 1,
        .heat = &esp32_heat,
    };
    SnapshotWriter writer;
    snapshot_writer_init(&writer, write_fn, write_ctx);
    int err = kernel_snapshot_save(&save, &writer);
    snapshot_writer_release(&writer);
    free(threads);
    if (err) snprintf(err_msg, err_cap, "%s", save.message[0] ? save.message : "save failed");
    return err;
}

static int save_one_esp32_process(Esp32Process *self, SnapshotMemberRole role,
                                  uint64_t (*desc_key)(const GuestFdResource *), SnapshotBuffer *out_buf,
                                  char *err_msg, size_t err_cap) {
    int err = save_one_esp32_process_write(self, role, desc_key, esp32_snapshot_collect, out_buf, err_msg, err_cap);
    if (err) {
        free(out_buf->data);
        *out_buf = (SnapshotBuffer){0};
    }
    return err;
}

typedef struct {
    Esp32Process *procs[SNAPSHOT_SESSION_LIMIT];
} Esp32SessionSaveCtx;

static int esp32_capture_member_cb(void *host, unsigned index, uint32_t pid, SnapshotMemberRole role,
                                   SnapshotBuffer *out_buf, char *err_msg, size_t err_cap) {
    (void)pid;
    Esp32SessionSaveCtx *ctx = host;
    return save_one_esp32_process(ctx->procs[index], role,
                                  role == SNAPSHOT_STANDALONE ? NULL : esp32_snapshot_description_key,
                                  out_buf, err_msg, err_cap);
}

static int esp32_snapshot_take_and_upload(void) {
    worker.snap_requested = 0;
    worker.snap_done = 1;
    if (!worker.first || !worker.snap_out_url[0]) return -LINUX_EINVAL;

    Esp32SessionSaveCtx ctx = {0};
    uint32_t pids[SNAPSHOT_SESSION_LIMIT] = {0};
    unsigned proc_count = 0;
    if (worker.first->process.tasks && !worker.first->ended) {
        ctx.procs[proc_count] = worker.first;
        pids[proc_count++] = (uint32_t)worker.first->process.pid;
    }
    for (KernelProcess *kp = worker.inprocess.set.first; kp; kp = kp->set_next) {
        if (kp == &worker.first->process || !kp->tasks || process_of(kp)->ended) continue;
        if (proc_count >= SNAPSHOT_SESSION_LIMIT) break;
        ctx.procs[proc_count] = process_of(kp);
        pids[proc_count++] = (uint32_t)kp->pid;
    }
    if (!proc_count) return -LINUX_ESRCH;

    // We are migrating out and exiting: release the 1.5 MiB IR cache and reclaim cold pages
    // first so PSRAM has ample headroom for multi-process snapshot buffers and TLS/HTTP PUT.
    ir_cache_destroy(&worker.cache);
    esp32_worker_reclaim(NULL, 256);

    int64_t t0 = host_clock_monotonic_ns();
    char err_msg[256] = {0};
    Esp32SlabBuf slabs = {0};
    int err;
    if (proc_count == 1) {
        // Standalone VMIASNAP into 32 KiB slabs: zero large contiguous reallocs in fragmented PSRAM.
        err = save_one_esp32_process_write(ctx.procs[0], SNAPSHOT_STANDALONE, NULL,
                                           esp32_slab_collect, &slabs, err_msg, sizeof(err_msg));
    } else {
        const KernelSnapshotSessionSaveOps ops = {.capture_member = esp32_capture_member_cb};
        err = kernel_snapshot_session_save(esp32_slab_collect, &slabs, pids, proc_count, &ops, &ctx,
                                           err_msg, sizeof(err_msg));
    }
    if (err || !slabs.head) {
#ifdef ESP_PLATFORM
        fprintf(stderr, "vmia-esp32: snapshot save failed (%d) slabs=%zu chunks=%zu psram_free=%zu psram_max=%zu sram_free=%zu sram_max=%zu: %s\n",
                err, slabs.total, esp32_memory_active_chunks(),
                heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
                heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                err_msg[0] ? err_msg : "error");
#else
        fprintf(stderr, "vmia-esp32: snapshot save failed (%d) slabs_total=%zu chunks=%zu: %s\n",
                err, slabs.total, esp32_memory_active_chunks(), err_msg[0] ? err_msg : "error");
#endif
        esp32_slab_buf_free(&slabs);
        return err ? err : -LINUX_EIO;
    }
    int64_t t_saved = host_clock_monotonic_ns();
    char put_err[128] = {0};
    int perr = esp32_http_put_slabs(worker.snap_out_url, slabs.head, slabs.total, put_err, sizeof(put_err));
    int64_t t_put = host_clock_monotonic_ns();
    size_t snap_bytes = slabs.total;
    esp32_slab_buf_free(&slabs);
    if (perr) {
        fprintf(stderr, "vmia-esp32: snapshot upload failed (%d): %s\n", perr, put_err[0] ? put_err : "error");
        return perr;
    }
    printf("[vmia-esp32] snapshot uploaded: %zu bytes -> %s (save=%lldms put=%lldms)\n",
           snap_bytes, worker.snap_out_url,
           (long long)((t_saved - t0) / 1000000),
           (long long)((t_put - t_saved) / 1000000));
    fflush(stdout);
    finish(0);
    return 0;
}

static void run_sched_loop(void) {
    worker.stdio.on_output = on_guest_output;
    worker.stdio.on_output_ctx = NULL;
    while (!worker.finished) {
        pump_console_input();
        int64_t deadline = -1;
        int ran = kernel_sched_step(&worker.sched, &deadline);
        let_go();
        wasm_stdio_flush(&worker.stdio);
        if (worker.snap_requested && !worker.finished) {
            if (esp32_snapshot_take_and_upload() != 0) finish(125);
            break;
        }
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

// ---- Program loading & process creation ---------------------------------------------------------

static int install_program(Esp32Process *self, Esp32Thread *t) {
    return nommu_x86_install_program(&self->space, &worker.instance.instance, &self->program, ESP32_STACK_BYTES,
                                     &worker.cpu_aux, &worker.env, &t->s);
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

static const HostTask host_task;

static Esp32Process *make_process(void) {
    Esp32Process *self = calloc(1, sizeof(*self));
    if (!self) return NULL;
    if (esp32_space_init(&self->space)) {
        free(self);
        return NULL;
    }
    if (esp32_swap_init(&self->swap, &self->space)) {
        esp32_space_destroy(&self->space);
        free(self);
        return NULL;
    }
    self->serial = ++worker.processes_made;
    self->space.memory.objects = worker.instance.instance.objects;
    exec_hooks_set(&self->space.memory, &exec_hooks, self);
    // Field by field into calloc's zeros, never as a value: KernelProcess is over a megabyte
    // (core/task/task.h), more than a stack it may be built on holds.
    self->process.machine = GUEST_X86_64;
    self->process.abi = &guest_abi_x86_64;
    self->process.host = wasm_host_system(&host_worker, &nommu_host_mem, &host_task);
    self->process.memory = &self->space.memory;
    self->process.files = &self->kernel_files;
    self->process.sockets = &self->sockets;
    self->process.instance = &worker.instance.instance;
    self->process.sched = &worker.sched;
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
    esp32_swap_destroy(&self->swap);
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
    (void)esp32_swap_fault_all(&from->swap);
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
    return nommu_x86_arch_prctl(&t->s, &t->process->space.memory, code, addr);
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
    KernelSnapshotDeviceInbox dev_inbox;
} Esp32SessionRestoreHost;

static int esp32_extra_section_cb(KernelSnapshotRestore *restore, uint32_t type, uint32_t flags,
                                  SnapshotReader *in) {
    (void)flags;
    if (type != SNAPSHOT_DEVICE || !in->size || !restore->extra_section_ctx) return 0;
    return kernel_snapshot_device_inbox_push((KernelSnapshotDeviceInbox *)restore->extra_section_ctx, in);
}

static int esp32_after_all_cb(void *host, struct KernelSnapshotObject **shared_objects,
                              char *err_msg, size_t err_cap) {
    Esp32SessionRestoreHost *h = host;
    if (!h->dev_inbox.count) return 0;
    KernelSnapshotDevices devs;
    kernel_snapshot_devices_init(&devs);
    // ESP32 is currently headless/device-less: OPTIONAL devices are skipped cleanly;
    // REQUIRED devices (e.g. display.wayland) fail fast with a clear diagnostic.
    int err = kernel_snapshot_device_inbox_restore_all(&h->dev_inbox, &devs, &h->leader->kernel_files,
                                                       shared_objects, err_msg, err_cap);
    kernel_snapshot_devices_destroy(&devs);
    kernel_snapshot_device_inbox_destroy(&h->dev_inbox);
    return err;
}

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
        .extra_section = esp32_extra_section_cb,
        .extra_section_ctx = &h->dev_inbox,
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
        int dec_err = x86_cpu_state_restore(&t->s, &t->regs, t->xsave, sizeof t->xsave, &worker.env, &guest_abi_x86_64,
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
    // The restored process table knows no host of any process (snapshot_process_table.c,
    // take_record): each says it runs here, the leader too, or no signal of a process group (the
    // terminal's SIGINT, SIGWINCH; kill(0, ...)) reaches it (process_table.c, signal_group).
    if (!is_leader) kernel_process_set_add(&worker.inprocess.set, &proc->process);
    (void)kernel_ptable_set_host(worker.instance.instance.processes, proc->process.pid, HOST_PROCESS, 0);
    return 0;
}

int vmia_esp32_restore_url(const void *rootfs_pack, size_t rootfs_size, const char *snapshot_url, int lazy) {
    VmiaEsp32InputRead saved_input = worker.input_read;
    void *saved_ctx = worker.input_ctx;
    char saved_put_url[sizeof(worker.snap_out_url)];
    char saved_trigger[sizeof(worker.snap_out_trigger)];
    memcpy(saved_put_url, worker.snap_out_url, sizeof(saved_put_url));
    memcpy(saved_trigger, worker.snap_out_trigger, sizeof(saved_trigger));
    memset(&worker, 0, sizeof(worker));
    worker.input_read = saved_input;
    worker.input_ctx = saved_ctx;
    memcpy(worker.snap_out_url, saved_put_url, sizeof(saved_put_url));
    memcpy(worker.snap_out_trigger, saved_trigger, sizeof(saved_trigger));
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
    worker.mounts.vfs.proc.cpu = &worker.cpu;
    if (wasm_stdio_open(&worker.stdio, &self->files)) return 125;

    Esp32SessionRestoreHost *sh = calloc(1, sizeof(*sh));
    if (!sh) return 125;
    sh->leader = self;
    sh->lazy = lazy;
    char err_msg[256] = {0};
    const KernelSnapshotSessionRestoreOps sops = {
        .prepare_member = esp32_prepare_member_cb,
        .finish_member = esp32_finish_member_cb,
        .after_all = esp32_after_all_cb,
    };

    int64_t t_init = host_clock_monotonic_ns();
    int err = kernel_snapshot_session_restore(&worker.lazy_source, &sops, sh, err_msg, sizeof(err_msg));
    if (!err && !worker.stdio.console)
        (void)kernel_pty_attach_console(&worker.instance.instance, &self->files, &worker.stdio.console);
    kernel_snapshot_device_inbox_destroy(&sh->dev_inbox);
    free(sh);
    if (err) {
        fprintf(stderr, "vmia-esp32: restore failed (%d): %s\n", err, err_msg[0] ? err_msg : "error");
        return 125;
    }
    int64_t t_restore = host_clock_monotonic_ns();
    uint64_t http_restore_ns = worker.lazy_http.read_ns;
    uint32_t http_restore_reqs = worker.lazy_http.range_requests;
    uint64_t http_restore_bytes = worker.lazy_http.bytes_read;

    esp32_memory_set_reclaim(esp32_worker_reclaim, NULL, ESP32_RECLAIM_SOFT_CHUNKS);
    int64_t t_run0 = host_clock_monotonic_ns();
    run_sched_loop();
    esp32_memory_set_reclaim(NULL, NULL, 0);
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
    printf("[vmia-esp32] swap stats: evicted(zero=%llu zram=%llu flash=%llu) faulted_in=%llu peak_zram=%zuB peak_flash=%u peak_chunks=%zu\n",
           (unsigned long long)self->swap.evicted_zero,
           (unsigned long long)self->swap.evicted_zram,
           (unsigned long long)self->swap.evicted_flash,
           (unsigned long long)self->swap.faulted_in,
           self->swap.peak_zram_bytes,
           (unsigned)self->swap.peak_flash_used,
           esp32_memory_peak_chunks());
    fflush(stdout);
    return worker.status;
}

static int vmia_esp32_run_internal(const void *rootfs_pack, size_t rootfs_size, int argc, const char *const *argv,
                                   int tty, unsigned cols, unsigned rows, VmiaEsp32InputRead input_read,
                                   void *input_ctx) {
    char saved_put_url[sizeof(worker.snap_out_url)];
    char saved_trigger[sizeof(worker.snap_out_trigger)];
    memcpy(saved_put_url, worker.snap_out_url, sizeof(saved_put_url));
    memcpy(saved_trigger, worker.snap_out_trigger, sizeof(saved_trigger));
    memset(&worker, 0, sizeof(worker));
    worker.input_read = input_read;
    worker.input_ctx = input_ctx;
    memcpy(worker.snap_out_url, saved_put_url, sizeof(saved_put_url));
    memcpy(worker.snap_out_trigger, saved_trigger, sizeof(saved_trigger));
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
    worker.mounts.vfs.proc.cpu = &worker.cpu;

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

    esp32_memory_set_reclaim(esp32_worker_reclaim, NULL, ESP32_RECLAIM_SOFT_CHUNKS);
    run_sched_loop();
    esp32_memory_set_reclaim(NULL, NULL, 0);
    wasm_stdio_flush(&worker.stdio);
    printf("[vmia-esp32] swap stats: evicted(zero=%llu zram=%llu flash=%llu) faulted_in=%llu peak_zram=%zuB peak_flash=%u peak_chunks=%zu\n",
           (unsigned long long)self->swap.evicted_zero,
           (unsigned long long)self->swap.evicted_zram,
           (unsigned long long)self->swap.evicted_flash,
           (unsigned long long)self->swap.faulted_in,
           self->swap.peak_zram_bytes,
           (unsigned)self->swap.peak_flash_used,
           esp32_memory_peak_chunks());
    fflush(stdout);
    return worker.status;
}

int vmia_esp32_run(const void *rootfs_pack, size_t rootfs_size, int argc, const char *const *argv) {
    return vmia_esp32_run_internal(rootfs_pack, rootfs_size, argc, argv, 0, 0, 0, NULL, NULL);
}

int vmia_esp32_run_console(const void *rootfs_pack, size_t rootfs_size, int argc, const char *const *argv,
                           unsigned cols, unsigned rows, VmiaEsp32InputRead input_read, void *input_ctx) {
    return vmia_esp32_run_internal(rootfs_pack, rootfs_size, argc, argv, 1, cols, rows, input_read, input_ctx);
}
