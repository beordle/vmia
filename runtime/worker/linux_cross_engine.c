// The engine of the programs the host's shadow engine does not run (linux_cross_engine.h): the IR JIT
// (cross_elf.h), with a host fork, vfork, execve and threads, each of which has an executable arena
// of its own.

#include "worker/linux_cross_engine.h"

#include "abi/cpu_model.h"
#include "arch/ir/ir_jit_share.h"
#include "core/event/kernel_lock.h"
#include "core/linux_errno.h"
#include "core/task/exec_hooks.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"
#include "core/util/debug_options.h"
#include "core/util/cache_budget.h"
#include "host/linux/broker.h"
#include "host/linux/syscall_filter.h"
#include "worker/cross_elf.h"

#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__aarch64__)
#include "arch/ir/emit_aarch64.h"
#define HOST_NAME "aarch64"
#define HOST_EMIT ir_a64_emit_jit
#define HOST_EMIT_RELOC ir_a64_emit_jit_reloc
#else
#include "arch/ir/emit_x86_64.h"
#define HOST_NAME "x86_64"
#define HOST_EMIT ir_x64_emit_jit
#define HOST_EMIT_RELOC ir_x64_emit_jit_reloc
#endif

// The arenas are writable and executable at once; code written there is made the instruction stream's
// (nothing to do on x86-64).
static void code_written(void *code, size_t used, void *context) {
    (void)context;
    if (used) __builtin___clear_cache((char *)code, (char *)code + used);
}

static const IrJitExecOps exec_ops = {.end_write = code_written};
static const IrJitShareExecOps share_exec_ops = {.end_write = code_written};

typedef struct {
    LinuxAddressSpace *space;
    _Atomic uint64_t map_gen;
} JitSpace;

typedef struct {
    CrossThread *core;
    void *arena;
    size_t arena_cap;
    LinuxGuestThread *thread;
    JitSpace *space;
} JitThread;

enum {
    SHARED_META_BYTES = 32u * 1024u * 1024u,
    SHARED_CODE_BYTES = 32u * 1024u * 1024u,
    PRIVATE_JIT_BYTES = 2u * 1024u * 1024u,
};

static struct {
    LinuxSyscallHandler handler;
    LinuxSafePoint safe_point;
    void (*sent_signal)(int signal, siginfo_t *info, void *context);
    IrJitShare share;
    void *share_meta_buf;
    void *share_code_buf;
    int share_enabled;
    const GuestCpuModel *cpu;
    void (*failed)(LinuxGuestThread *thread);
    int root_pid;
    IrJitShareBuildId build_id;
    int have_build_id;
    int cache_keeping;
    int cache_saved;
    int stats_dumped;
} engine;

static inline JitThread *jit_of(LinuxGuestThread *thread) {
    return (JitThread *)thread->engine_state;
}

static void jit_on_fault(int signal, siginfo_t *info, void *context) {
    if (info->si_code <= 0 && engine.sent_signal) {
        engine.sent_signal(signal, info, context);
        return;
    }
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    sigaction(signal, &action, NULL);
    linux_signal_self(signal);
}

static void jit_invalidate(void *backend, uint64_t start, size_t size) {
    (void)start;
    (void)size;
    atomic_fetch_add_explicit(&((JitSpace *)backend)->map_gen, 1, memory_order_release);
}

static void jit_noop(void *backend) { (void)backend; }

static const ExecHooks jit_exec_hooks = {
    .invalidate = jit_invalidate,
    .host_block = jit_noop,
    .host_unblock = jit_noop,
};

static uint64_t jit_fnv1a(uint64_t h, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

static int jit_fd_read(void *ctx, void *dst, size_t len) {
    int fd = *(const int *)ctx;
    uint8_t *p = (uint8_t *)dst;
    size_t done = 0;
    while (done < len) {
        ssize_t n = read(fd, p + done, len - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

static int jit_fd_write(void *ctx, const void *src, size_t len) {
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

void linux_cross_engine_capture_build(void) {
    struct stat st;
    if (stat("/proc/self/exe", &st) != 0) return;
    engine.build_id = (IrJitShareBuildId){
        .words = {
            (uint64_t)st.st_dev,
            (uint64_t)st.st_ino,
            (uint64_t)st.st_size,
            (uint64_t)st.st_mtim.tv_sec * UINT64_C(1000000000) + (uint64_t)st.st_mtim.tv_nsec,
            (uint64_t)st.st_ctim.tv_sec * UINT64_C(1000000000) + (uint64_t)st.st_ctim.tv_nsec,
        },
    };
    engine.have_build_id = 1;
}

void linux_cross_engine_take(const RunSpec *spec, const char *cache_dir) {
    if (!engine.share_enabled || !engine.have_build_id || !cache_dir || !*cache_dir ||
        !spec || !spec->argv.count || !spec->argv.items[0] || debug_option("no-translation-cache")) {
        return;
    }
    static const char tag[] = "linux-" HOST_NAME "-ir-jit-aarch64-v1";
    const char *root_id = (spec->root.host && *spec->root.host) ? spec->root.host
                          : (spec->root_source ? spec->root_source : "");
    const char *cpu_id = (spec->cpu && *spec->cpu) ? spec->cpu : "default";
    const char *prog_id = spec->argv.items[0];
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    h = jit_fnv1a(h, tag, sizeof(tag));
    h = jit_fnv1a(h, &engine.build_id, sizeof(engine.build_id));
    h = jit_fnv1a(h, root_id, strlen(root_id) + 1u);
    h = jit_fnv1a(h, cpu_id, strlen(cpu_id) + 1u);
    h = jit_fnv1a(h, prog_id, strlen(prog_id) + 1u);
    char file[32];
    snprintf(file, sizeof(file), "%016llx", (unsigned long long)h);
    int fd = linux_broker_cache(LINUX_BROKER_CACHE_OPEN, file);
    if (fd < 0 && errno != ENOENT) return;
    engine.cache_keeping = 1;
    if (fd >= 0) {
        int rc = ir_jit_share_load(&engine.share, (const IrGuest *const[]){cross_guest_aarch64.ir, cross_guest_arm.ir}, 2,
                                   &engine.build_id, jit_fd_read, &fd);
        (void)linux_broker_cache(rc == 0 ? LINUX_BROKER_CACHE_TAKEN : LINUX_BROKER_CACHE_REFUSED, NULL);
        (void)close(fd);
    }
}

void linux_cross_engine_keep(void) {
    if (engine.root_pid == 0 || getpid() != engine.root_pid) return;
    if (engine.share_enabled && engine.cache_keeping && !engine.cache_saved) {
        engine.cache_saved = 1;
        engine.cache_keeping = 0;
        uint64_t pub = 0, loaded = ir_jit_share_loaded_count(&engine.share);
        size_t mused = 0, cused = 0;
        ir_jit_share_stats(&engine.share, &pub, NULL, &mused, &cused);
        const char *lim_opt = debug_option("translation-cache-limit");
        uint64_t limit = lim_opt ? strtoull(lim_opt, NULL, 0) : CACHE_BUDGET_MOST; // the broker's budget after
        if ((uint64_t)mused + (uint64_t)cused > limit) {
            int fd = linux_broker_cache(LINUX_BROKER_CACHE_WRITE, NULL);
            if (fd >= 0) (void)close(fd);
            (void)linux_broker_cache(LINUX_BROKER_CACHE_DROP, NULL);
        } else if ((loaded == 0 && pub > 0) || (pub > loaded && (pub - loaded) >= 8u)) {
            int fd = linux_broker_cache(LINUX_BROKER_CACHE_WRITE, NULL);
            int ok = (fd >= 0 &&
                      ir_jit_share_save(&engine.share, &engine.build_id, jit_fd_write, &fd) == 0);
            if (fd >= 0) (void)close(fd);
            (void)linux_broker_cache(ok ? LINUX_BROKER_CACHE_KEEP : LINUX_BROKER_CACHE_DISCARD, NULL);
        }
    }
    if (debug_option("shadow-stats") != NULL && !engine.stats_dumped) {
        engine.stats_dumped = 1;
        uint64_t pub = 0, hits = 0, loaded = 0;
        size_t mused = 0, cused = 0;
        if (engine.share_enabled) {
            ir_jit_share_stats(&engine.share, &pub, &hits, &mused, &cused);
            loaded = ir_jit_share_loaded_count(&engine.share);
        }
        fprintf(stderr,
                "[ir-jit-share] enabled=%d published=%llu hits=%llu meta_used=%zu code_used=%zu loaded=%llu\n",
                engine.share_enabled, (unsigned long long)pub, (unsigned long long)hits,
                mused, cused, (unsigned long long)loaded);
    }
}

static const char *jit_init(const LinuxEngineConfig *config) {
    engine.handler = config->handler;
    engine.safe_point = config->safe_point;
    engine.sent_signal = config->sent_signal;
    engine.cpu = config->model;
    engine.failed = config->failed;
    engine.root_pid = getpid();
    struct sigaction action = {.sa_sigaction = jit_on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, LINUX_KICK_SIGNAL);
    const int caught[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (size_t i = 0; i < sizeof(caught) / sizeof(caught[0]); ++i)
        if (sigaction(caught[i], &action, NULL)) return "cannot install IR JIT signal handlers";

    const char *share_opt = debug_option("shadow-share");
    int want_share = !(share_opt && strcmp(share_opt, "off") == 0);
    if (want_share && !engine.share_enabled) {
        void *mbuf = mmap(NULL, SHARED_META_BYTES, PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        void *cbuf = mmap(NULL, SHARED_CODE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                          MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (mbuf != MAP_FAILED && cbuf != MAP_FAILED &&
            ir_jit_share_init(&engine.share, (uint8_t *)mbuf, SHARED_META_BYTES,
                              (uint8_t *)cbuf, SHARED_CODE_BYTES, &share_exec_ops) == 0) {
            ir_jit_share_set_reloc_emitter(&engine.share, HOST_EMIT_RELOC);
            engine.share_meta_buf = mbuf;
            engine.share_code_buf = cbuf;
            engine.share_enabled = 1;
        } else {
            if (mbuf != MAP_FAILED) munmap(mbuf, SHARED_META_BYTES);
            if (cbuf != MAP_FAILED) munmap(cbuf, SHARED_CODE_BYTES);
        }
    }
    if (debug_option("shadow-stats") != NULL) (void)atexit(linux_cross_engine_keep);
    return NULL;
}

static const char *jit_open(LinuxAddressSpace *space, LinuxEngineSpace **opened) {
    JitSpace *esp = calloc(1, sizeof(*esp));
    if (!esp) return "no memory for IR JIT space";
    esp->space = space;
    if (engine.share_enabled && !guest_window_active(&space->window.view) && !space->arena_end &&
        space->low <= UINT64_C(0x180000000000) && space->high >= UINT64_C(0x400000000000)) {
        space->lib_hint_low = UINT64_C(0x180000000000);
        space->lib_hint_high = UINT64_C(0x380000000000);
    }
    atomic_init(&esp->map_gen, 1);
    exec_hooks_set(&space->memory, &jit_exec_hooks, esp);
    *opened = (LinuxEngineSpace *)(void *)esp;
    return NULL;
}

static void jit_free_thread(JitThread *jt) {
    if (!jt) return;
    if (jt->core) cross_thread_free(jt->core);
    if (jt->arena && jt->arena != MAP_FAILED) munmap(jt->arena, jt->arena_cap);
    free(jt);
}

static JitThread *jit_alloc_thread(JitSpace *esp, const JitThread *parent,
                                          const void *parent_regs,
                                          uint64_t stack, uint64_t tls) {
    size_t cap = engine.share_enabled ? PRIVATE_JIT_BYTES
                                       : (parent ? (4u * 1024u * 1024u) : (16u * 1024u * 1024u));
    void *arena = mmap(NULL, cap, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (arena == MAP_FAILED) return NULL;
    JitThread *jt = calloc(1, sizeof(*jt));
    if (!jt) {
        munmap(arena, cap);
        return NULL;
    }
    jt->arena = arena;
    jt->arena_cap = cap;
    jt->space = esp;
    jt->core = parent
                   ? cross_thread_clone(parent->core, parent_regs, &esp->space->memory, &esp->map_gen,
                                          engine.cpu, &exec_ops, HOST_EMIT, arena, cap, stack, tls)
                   : cross_thread_new(&cross_guest_aarch64, &esp->space->memory, &esp->map_gen,
                                        engine.cpu, &exec_ops, HOST_EMIT, arena, cap);
    if (!jt->core) {
        munmap(arena, cap);
        free(jt);
        return NULL;
    }
    if (engine.share_enabled) cross_thread_attach_share(jt->core, &engine.share);
    return jt;
}

static int jit_attach(LinuxGuestThread *thread, LinuxEngineSpace *engine_space, void *dispatch_top) {
    (void)dispatch_top;
    JitSpace *esp = (JitSpace *)(void *)engine_space;
    JitThread *jt = jit_of(thread);
    int created = !jt;
    if (created && !(jt = jit_alloc_thread(esp, NULL, NULL, 0, thread->guest_fs))) return -LINUX_ENOMEM;
    int error = linux_thread_prepare(thread);
    if (error) {
        if (created) jit_free_thread(jt);
        return error;
    }
    jt->thread = thread;
    jt->space = esp;
    thread->engine_state = jt;
    return 0;
}

static void jit_exec(LinuxEngineSpace *engine_space) {
    jit_invalidate(engine_space, 0, 0);
}

static void jit_start(LinuxGuestThread *thread, const LinuxProgram *program, GuestContext *regs) {
    JitThread *jt = jit_of(thread);
    if (cross_thread_start(jt->core, cross_guest(program->machine), program->entry, program->sp, thread->guest_fs, regs))
        engine.failed(thread);
}

static int jit_copy_thread(LinuxGuestThread *parent, LinuxGuestThread *child,
                               LinuxEngineSpace *engine_space, uint64_t stack) {
    JitSpace *esp = (JitSpace *)(void *)engine_space;
    JitThread *pjt = jit_of(parent);
    const void *parent_regs = (parent && parent->task) ? parent->task->regs : NULL;
    // If parent's TLS changed via `MSR TPIDR_EL0` without a syscall, honor `child->guest_fs`
    // (which clone_thread set to `request.tls` on CLONE_SETTLS, or `parent->guest_fs` otherwise).
    JitThread *jt = jit_alloc_thread(esp, pjt, parent_regs, stack, child->guest_fs);
    if (!jt) return -LINUX_ENOMEM;
    jt->thread = child;
    child->engine_state = jt;
    return 0;
}

static int jit_clone(LinuxGuestThread *parent, LinuxGuestThread *child, uint64_t stack) {
    return jit_copy_thread(parent, child, (LinuxEngineSpace *)(void *)jit_of(parent)->space, stack);
}

static int jit_fork(LinuxGuestThread *parent, LinuxGuestThread *child,
                        LinuxEngineSpace *engine_space, uint64_t stack) {
    return jit_copy_thread(parent, child, engine_space, stack);
}

static void jit_close(LinuxEngineSpace *engine_space) {
    JitSpace *esp = (JitSpace *)(void *)engine_space;
    if (esp->space->memory.exec_backend == esp) exec_hooks_set(&esp->space->memory, NULL, NULL);
    free(esp);
}

static _Noreturn void jit_resume(LinuxGuestThread *thread) {
    JitThread *jt = jit_of(thread);
    KernelTask *task = thread->task;
    _Alignas(64) uint64_t regs_buf[CROSS_CONTEXT_WORDS];

    for (;;) {
        if (atomic_load(&thread->interrupted) || task->exiting ||
            atomic_load_explicit(&task->process->freezing, memory_order_acquire) ||
            kernel_signal_deliverable(task)) {
            thread->guest_fs = cross_thread_get_tls(jt->core);
            cross_thread_save_regs(jt->core, regs_buf, 0);
            engine.safe_point(thread, (GuestContext *)(void *)regs_buf, NULL);
            cross_thread_load_regs(jt->core, regs_buf, thread->guest_fs);
        }

        IrExit ex;
        uint64_t nr = 0;
        uint64_t call_args[6] = {0};
        KernelGuestFault fault = {0};
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        const KernelTask *first = task->process->tasks;
        uint64_t budget = first && first->next_task ? 256u : 1024u; // others wait for the lock
        int rc = cross_thread_run_slice(jt->core, budget, &ex, &nr, call_args, &fault);
        kernel_lock_release(task);

        if (rc != 0) {
            fprintf(stderr, "vmia: IR JIT execution failed\n");
            engine.failed(thread);
        }
        if (ex.kind == IR_EXIT_JUMP) continue;

        if (ex.kind == IR_EXIT_SYSCALL) {
            thread->guest_fs = cross_thread_get_tls(jt->core);
            cross_thread_save_regs(jt->core, regs_buf, 1);
            GuestSyscall call = {
                .number = nr,
                .args = {call_args[0], call_args[1], call_args[2],
                         call_args[3], call_args[4], call_args[5]},
                .regs = (GuestContext *)(void *)regs_buf,
            };
            engine.handler(thread, &call);
            cross_thread_load_regs(jt->core, regs_buf, thread->guest_fs);
            continue;
        }

        if (ex.kind == IR_EXIT_FAULT || ex.kind == IR_EXIT_TRAP) {
            thread->guest_fs = cross_thread_get_tls(jt->core);
            cross_thread_save_regs(jt->core, regs_buf, 0);
            engine.safe_point(thread, (GuestContext *)(void *)regs_buf, &fault);
            cross_thread_load_regs(jt->core, regs_buf, thread->guest_fs);
            continue;
        }

        fprintf(stderr, "vmia: guest stopped (kind=%u trap=%u fault=%u pc=%#llx addr=%#llx)\n",
                ex.kind, ex.trap, ex.fault, (unsigned long long)ex.pc, (unsigned long long)ex.info);
        engine.failed(thread);
    }
}

static _Noreturn void jit_enter(LinuxGuestThread *thread, GuestContext *regs) {
    cross_thread_load_regs(jit_of(thread)->core, regs, thread->guest_fs);
    jit_resume(thread);
}

static int jit_restore(LinuxGuestThread *thread, const unsigned char *record, size_t size) {
    (void)thread;
    (void)record;
    (void)size;
    return -LINUX_ENOTSUP;
}

static void jit_detach(LinuxGuestThread *thread) {
    linux_thread_release(thread);
    jit_free_thread(jit_of(thread));
    thread->engine_state = NULL;
}

static void jit_forget(LinuxGuestThread *thread) {
    linux_thread_forget(thread);
    jit_free_thread(jit_of(thread));
    thread->engine_state = NULL;
}

static void jit_kick(LinuxGuestThread *thread) {
    atomic_store(&thread->interrupted, 1);
    linux_thread_kick(thread);
}

static void jit_interrupted(LinuxGuestThread *thread, void *context) {
    (void)thread;
    (void)context;
}

static int64_t jit_arch_prctl(LinuxGuestThread *thread, uint64_t code, uint64_t argument) {
    (void)thread;
    (void)code;
    (void)argument;
    return -LINUX_ENOSYS;
}

static void jit_thread_bases(LinuxGuestThread *thread, int set, uint64_t base[2]) {
    JitThread *jt = jit_of(thread);
    if (set) {
        thread->guest_fs = base[0];
        if (jt && jt->core) cross_thread_set_tls(jt->core, base[0]);
    } else {
        base[0] = (jt && jt->core) ? cross_thread_get_tls(jt->core) : thread->guest_fs;
        base[1] = 0;
    }
}

const LinuxEngine linux_cross_engine = {
    .name = "IR JIT",
    .init = jit_init,
    .open = jit_open,
    .attach = jit_attach,
    .exec = jit_exec,
    .start = jit_start,
    .clone = jit_clone,
    .fork = jit_fork,
    .close = jit_close,
    .resume = jit_resume,
    .enter = jit_enter,
    .restore = jit_restore,
    .detach = jit_detach,
    .forget = jit_forget,
    .kick = jit_kick,
    .interrupted = jit_interrupted,
    .arch_prctl = jit_arch_prctl,
    .thread_bases = jit_thread_bases,
};

const DebugOptionInfo linux_cross_debug_options[] = {
    {"shadow-share", "off", "ARM programs: each process translates for itself"},
    {"shadow-stats", NULL, "ARM programs: what the translator did, as the instance ends"},
    {"no-translation-cache", NULL, "ARM programs: take no translations of earlier runs, and keep none"},
    {"translation-cache-limit", "BYTES", "ARM programs: the most bytes of translations kept between runs"},
    {NULL, NULL, NULL},
};
