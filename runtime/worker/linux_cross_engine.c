// The engine of the programs the host's shadow engine does not run (linux_cross_engine.h): the IR JIT
// (cross_elf.h), with a host fork, vfork, execve and threads, each of which has an executable arena
// of its own.

#include "worker/linux_cross_engine.h"

#include "abi/aarch64/registers.h"
#include "abi/cpu_model.h"
#include "arch/ir/ir_jit_share.h"
#include "core/event/kernel_lock.h"
#include "core/linux_errno.h"
#include "core/task/exec_hooks.h"
#include "core/instance/process_table.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"
#include "core/util/debug_options.h"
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
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#if defined(__aarch64__)
#include "arch/ir/emit_aarch64.h"
#define HOST_NAME "aarch64"
#define HOST_EMIT ir_a64_emit_jit
#define HOST_EMIT_RELOC ir_a64_emit_jit_reloc
#define HOST_CODE_MOVES 0
#else
#include "arch/ir/emit_x86_64.h"
#define HOST_NAME "x86_64"
#define HOST_EMIT ir_x64_emit_jit
#define HOST_EMIT_RELOC ir_x64_emit_jit_reloc
#define HOST_CODE_MOVES 1 // IrJitShare.movable
#endif

// The arenas are writable and executable at once; code written there is made the instruction stream's
// (nothing to do on x86-64).
static void code_written(void *code, size_t used, void *context) {
    (void)context;
    if (used) __builtin___clear_cache((char *)code, (char *)code + used);
}

static const IrJitExecOps exec_ops = {.end_write = code_written};

// The executor (linux_cross_engine.h) is what runs a guest's code on a thread and knows nothing of what
// the thread is otherwise: the instance's shared pool (linux_cross_executor_init), an address space's
// part (LinuxCrossSpace) and a thread's (LinuxCrossThread). The engine makes a LinuxEngine of it for a
// process that is its guest's throughout: the host's signals, the address space's ExecHooks, the
// registers at start, clone and fork.

struct LinuxCrossSpace {
    LinuxAddressSpace *space;
    CrossSpace shared; // what its threads share and its kernel tells them (worker/cross_elf.h)
};

struct LinuxCrossThread {
    CrossThread *core;
    void *arena;
    size_t arena_cap;
    LinuxCrossSpace *space;
};

// Reserved, not committed (MAP_NORESERVE): a page costs memory once a translation is in it. A
// whole Android boot publishes about 300,000 blocks, some 550 MiB of each, and as much again each
// time zygote starts again (ART puts the boot image at a new address). Offsets in the pool are
// 32-bit (arch/ir/ir_jit_share.c): below 4 GiB.
static const size_t SHARED_META_BYTES = (size_t)3 << 30;
static const size_t SHARED_CODE_BYTES = (size_t)3 << 30;

enum {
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
    char cache_file[32]; // the instance's file of translations, once linux_cross_engine_name named it
    char darwin_file[32]; // what it is when the first program is Darwin's
    int cache_keeping;
    int cache_saved;
    int stats_dumped;
    int exec_ready;  // linux_cross_executor_init ran in this host process, or in one it was forked from
    int count_exits; // --debug ir-jit-exits
    int count_jit;   // that, or --debug shadow-stats: the threads' counters are gathered
    _Atomic uint64_t counts[CROSS_EXIT_COUNTS]; // what this process's threads counted
} engine;

static inline LinuxCrossThread *jit_of(LinuxGuestThread *thread) {
    return (LinuxCrossThread *)thread->engine_state;
}

#if !defined(__aarch64__)
// The code this host thread's guest runs in, beside the shared pool's (jit_resume).
static _Thread_local struct {
    uintptr_t code;
    size_t bytes;
} running;

// Whether the memory of the program about to run is the host's at the same addresses, and nothing of
// the worker's is below IR_DIRECT_BITS (IrBlock.direct): so is a Darwin program's, whose address
// space ends there (darwin_arena), and no Linux AArch64 program's, which has 47 bits as the
// worker has. The worker's own memory is where the host puts a position-independent program's: its
// code, its heap and what it maps are looked at, a build of another kind being possible.
static int memory_is_direct(const LinuxAddressSpace *space, const void *arena) {
    static const char image;
    const GuestMemory *memory = &space->memory;
    const uint64_t end = UINT64_C(1) << IR_DIRECT_BITS;
    if (debug_option("no-direct-mmu") != NULL) return 0;
    if (!space->high || space->high > end || guest_window_active(&space->window.view) || memory->window ||
        memory->paged || memory->fixed_backing || memory->lazy || memory->swap)
        return 0;
    return (uintptr_t)&image >= end && (uintptr_t)sbrk(0) >= end && (uintptr_t)arena >= end &&
           (uintptr_t)__builtin_frame_address(0) >= end;
}

// A load or store of the guest's at its own address: its slow path takes it from here.
static int direct_fault(int signal, void *context) {
    if (signal != SIGSEGV && signal != SIGBUS) return 0;
    greg_t *regs = ((ucontext_t *)context)->uc_mcontext.gregs;
    const uintptr_t pc = (uintptr_t)regs[REG_RIP];
    uintptr_t to = 0;
    if (running.bytes)
        to = ir_x64_direct_fault(pc, running.code, running.bytes, (uint64_t)regs[REG_R15], signal == SIGBUS);
    if (!to && engine.share_enabled)
        to = ir_x64_direct_fault(pc, (uintptr_t)engine.share_code_buf, SHARED_CODE_BYTES, (uint64_t)regs[REG_R15],
                                 signal == SIGBUS);
    if (!to) return 0;
    regs[REG_RIP] = (greg_t)to;
    return 1;
}
#endif

static void jit_on_fault(int signal, siginfo_t *info, void *context) {
    if (info->si_code <= 0 && engine.sent_signal) {
        engine.sent_signal(signal, info, context);
        return;
    }
#if !defined(__aarch64__)
    if (direct_fault(signal, context)) return;
#endif
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    sigaction(signal, &action, NULL);
    linux_signal_self(signal);
}

static uint64_t jit_fnv1a(uint64_t h, const void *data, size_t len) {
    const unsigned char *p = (const unsigned char *)data;
    for (size_t i = 0; i < len; ++i) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

static uint64_t jit_now_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * UINT64_C(1000000) + (uint64_t)now.tv_nsec / 1000u;
}

// A save's writes: the file, and what they took (the rest of a save's time is the blobs' making).
typedef struct {
    int fd;
    uint64_t write_us;
} SaveFile;

static int jit_fd_write(void *ctx, const void *src, size_t len) {
    SaveFile *file = (SaveFile *)ctx;
    const uint8_t *p = (const uint8_t *)src;
    size_t done = 0;
    uint64_t started = jit_now_us();
    while (done < len) {
        ssize_t n = write(file->fd, p + done, len - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        done += (size_t)n;
    }
    file->write_us += jit_now_us() - started;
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

void linux_cross_engine_name(const RunSpec *spec, const char *cache_dir) {
    if (!engine.have_build_id || !cache_dir || !*cache_dir ||
        !spec || !spec->argv.count || !spec->argv.items[0] || debug_option("no-translation-cache")) {
        return;
    }
    static const char tag[] = "linux-" HOST_NAME "-ir-jit-aarch64-v1";
    const char *root_id = (spec->root.host && *spec->root.host) ? spec->root.host
                          : (spec->root_source ? spec->root_source : "");
    const char *cpu_id = (spec->cpu && *spec->cpu) ? spec->cpu : "default";
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    h = jit_fnv1a(h, tag, sizeof(tag));
    h = jit_fnv1a(h, &engine.build_id, sizeof(engine.build_id));
    h = jit_fnv1a(h, root_id, strlen(root_id) + 1u);
    h = jit_fnv1a(h, cpu_id, strlen(cpu_id) + 1u);
    const char *prog_id = spec->argv.items[0];
    static const char darwin[] = "";  // no program's name
    uint64_t program = jit_fnv1a(h, prog_id, strlen(prog_id) + 1u);
    snprintf(engine.cache_file, sizeof(engine.cache_file), "%016llx", (unsigned long long)program);
    snprintf(engine.darwin_file, sizeof(engine.darwin_file), "%016llx",
             (unsigned long long)jit_fnv1a(h, darwin, sizeof(darwin)));
}

void linux_cross_engine_name_darwin(void) {
    if (engine.cache_file[0]) memcpy(engine.cache_file, engine.darwin_file, sizeof(engine.cache_file));
}

// Attaches the file linux_cross_engine_name named to the pool linux_cross_executor_init made, once: mapped, not read,
// so that the instance pays for the blocks it takes (arch/ir/ir_jit_share.h, ir_jit_share_attach)
// and the file's pages are the host's page cache, not the instance's memory. The processes forked
// after it have the mapping and share the pool, and the translations they publish are kept when the
// instance ends. The table and the index, which every lookup that misses the pool reads, are asked
// for at once; the blocks come as they are wanted, in about the order the file has them.
static void share_take(void) {
    if (!engine.share_enabled || !engine.cache_file[0]) return;
    char file[sizeof(engine.cache_file)];
    memcpy(file, engine.cache_file, sizeof(file));
    engine.cache_file[0] = 0;
    int fd = linux_broker_cache(LINUX_BROKER_CACHE_OPEN, LINUX_BROKER_CACHE_CROSS, file);
    if (fd < 0 && errno != ENOENT) return;
    engine.cache_keeping = 1;
    if (fd >= 0) {
        uint64_t started = jit_now_us();
        const IrGuest *const guests[2] = {cross_guest_aarch64.ir, cross_guest_aarch32.ir};
        struct stat status;
        void *image = MAP_FAILED;
        if (!fstat(fd, &status) && status.st_size > 0 && (uint64_t)status.st_size <= SIZE_MAX)
            image = mmap(NULL, (size_t)status.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        int rc = image == MAP_FAILED ? -1
                                     : ir_jit_share_attach(&engine.share, guests, 2, &engine.build_id, image,
                                                           (size_t)status.st_size);
        if (rc == 0) {
            const IrJitShareFile *taken = &engine.share.file;
            uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE) - 1u;
            uintptr_t low = (uintptr_t)taken->table & ~page, high = (uintptr_t)taken->image + taken->bytes;
            (void)madvise((void *)low, high - low, MADV_WILLNEED);
            if (debug_option("shadow-stats") != NULL)
                fprintf(stderr, "[ir-jit-share] file bytes=%zu blocks=%u used_before=%u attach_us=%llu\n",
                        taken->bytes, taken->count, taken->hot_count,
                        (unsigned long long)(jit_now_us() - started));
        } else if (image != MAP_FAILED) {
            munmap(image, (size_t)status.st_size);
        }
        (void)linux_broker_cache(rc == 0 ? LINUX_BROKER_CACHE_TAKEN : LINUX_BROKER_CACHE_REFUSED,
                                 LINUX_BROKER_CACHE_CROSS, NULL);
        (void)close(fd);
    }
}

// Keeps the pool's translations when the instance ends, if it made enough new ones to be worth the
// file's rewriting: within the directory's budget, which the broker says (over it the save leaves
// out the least used blocks, not the file: arch/ir/ir_jit_share.h, ir_jit_share_save).
void linux_cross_engine_keep(void) {
    if (engine.root_pid == 0 || getpid() != engine.root_pid) return;
    IrJitShareSaved saved = {0};
    uint64_t save_us = 0, write_us = 0;
    int kept = -1; // not tried
    if (engine.share_enabled && engine.cache_keeping && !engine.cache_saved) {
        engine.cache_saved = 1;
        engine.cache_keeping = 0;
        uint64_t pub = 0;
        ir_jit_share_stats(&engine.share, &pub, NULL, NULL, NULL);
        if (pub >= 8u || (pub > 0 && ir_jit_share_file_blocks(&engine.share) == 0)) {
            uint64_t started = jit_now_us();
            uint64_t limit = linux_broker_cache_room(LINUX_BROKER_CACHE_CROSS);
            SaveFile file = {.fd = linux_broker_cache(LINUX_BROKER_CACHE_WRITE, LINUX_BROKER_CACHE_CROSS, NULL)};
            int ok = (file.fd >= 0 && limit != 0 &&
                      ir_jit_share_save(&engine.share, &engine.build_id, limit, jit_fd_write, &file, &saved) == 0);
            if (file.fd >= 0) (void)close(file.fd);
            write_us = file.write_us;
            kept = linux_broker_cache(ok ? LINUX_BROKER_CACHE_KEEP : LINUX_BROKER_CACHE_DISCARD,
                                      LINUX_BROKER_CACHE_CROSS, NULL) == 0 && ok;
            save_us = jit_now_us() - started;
        }
    }
    if (debug_option("shadow-stats") != NULL && !engine.stats_dumped) {
        engine.stats_dumped = 1;
        uint64_t pub = 0, hits = 0, loaded = 0, in_file = 0;
        size_t mused = 0, cused = 0;
        if (engine.share_enabled) {
            ir_jit_share_stats(&engine.share, &pub, &hits, &mused, &cused);
            loaded = ir_jit_share_loaded_count(&engine.share);
            in_file = ir_jit_share_file_blocks(&engine.share);
        }
        if (kept >= 0)
            fprintf(stderr,
                    "[ir-jit-share] save kept=%d bytes=%llu blocks=%u used=%u unused=%u over_limit=%u too_old=%u save_us=%llu write_us=%llu\n",
                    kept, (unsigned long long)saved.bytes, saved.blocks, saved.used, saved.kept, saved.over, saved.old,
                    (unsigned long long)save_us, (unsigned long long)write_us);
        fprintf(stderr,
                "[ir-jit-share] enabled=%d published=%llu hits=%llu meta_used=%zu code_used=%zu loaded=%llu file=%llu\n",
                engine.share_enabled, (unsigned long long)pub, (unsigned long long)hits,
                mused, cused, (unsigned long long)loaded, (unsigned long long)in_file);
    }
}

// What this process's threads counted, of every thread that gave its counts up: the IR JIT's own
// counters (--debug shadow-stats or ir-jit-exits) and, with --debug ir-jit-exits, how its blocks
// left; in brackets, how many of each kind the chain table (and for a return the return stack)
// would not have answered.
void linux_cross_engine_dump_counts(void) {
    if (!engine.count_jit) return;
    static const char *const names[IR_JIT_EXIT_KINDS] = {
        "self", "jump", "cond", "call", "call_ind", "return", "ind", "other",
    };
    static const char *const more[CROSS_JIT_COUNTS] = {
        "ras_hits", "compiled", "shared_hits", "executed", "smc", "arena_flushes", "chain_flushes", "links",
        "lookups", "revalidated", "evicted", "space_hits", "unshared",
    };
    char line[768];
    int at = 0;
    uint64_t total = 0;
    for (unsigned i = 1; i < CROSS_JIT_COUNTS; ++i) {
        uint64_t n = atomic_load_explicit(&engine.counts[2 * IR_JIT_EXIT_KINDS + i], memory_order_relaxed);
        total += n;
        at += snprintf(line + at, sizeof(line) - (size_t)at, " %s=%llu", more[i], (unsigned long long)n);
    }
    if (total) fprintf(stderr, "[ir-jit] pid=%d%s\n", (int)getpid(), line);
    if (!engine.count_exits) return;
    at = 0;
    for (unsigned i = 0; i < IR_JIT_EXIT_KINDS; ++i) {
        uint64_t n = atomic_load_explicit(&engine.counts[i], memory_order_relaxed);
        uint64_t miss = atomic_load_explicit(&engine.counts[IR_JIT_EXIT_KINDS + i], memory_order_relaxed);
        at += snprintf(line + at, sizeof(line) - (size_t)at, " %s=%llu(%llu)", names[i], (unsigned long long)n,
                       (unsigned long long)miss);
    }
    uint64_t ras = atomic_load_explicit(&engine.counts[2 * IR_JIT_EXIT_KINDS], memory_order_relaxed);
    fprintf(stderr, "[ir-jit-exits] pid=%d%s ras_hits=%llu\n", (int)getpid(), line, (unsigned long long)ras);
}

// The shared pool's savers' lock is a lock word of the instance's process table, so that one a
// saver's host process left held when it was killed is taken over rather than stopping every save
// after it (arch/ir/ir_jit_share.h, IrJitShareExecOps.lock; a publish takes no lock).
static void share_lock(void *ctx, _Atomic uint32_t *word) { kernel_ptable_lock_word(ctx, word); }
static void share_unlock(void *ctx, _Atomic uint32_t *word) {
    (void)ctx;
    kernel_ptable_unlock_word(word);
}

// The executor's part of a host process, once: the pool its instance's processes share translations
// in, made by the first of them to get here and inherited by those forked from it, and what it counts.
void linux_cross_executor_init(struct KernelProcessTable *processes) {
    if (engine.exec_ready) return;
    engine.exec_ready = 1;
    if (!engine.root_pid) engine.root_pid = getpid();
    const char *share_opt = debug_option("shadow-share");
    int want_share = !(share_opt && strcmp(share_opt, "off") == 0);
    if (want_share && !engine.share_enabled) {
        void *mbuf = mmap(NULL, SHARED_META_BYTES, PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        void *cbuf = mmap(NULL, SHARED_CODE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC,
                          MAP_SHARED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (mbuf != MAP_FAILED && cbuf != MAP_FAILED &&
            ir_jit_share_init(&engine.share, (uint8_t *)mbuf, SHARED_META_BYTES,
                              (uint8_t *)cbuf, SHARED_CODE_BYTES,
                              &(IrJitShareExecOps){.ctx = processes, .end_write = code_written,
                                                   .lock = share_lock, .unlock = share_unlock}) == 0) {
            ir_jit_share_set_reloc_emitter(&engine.share, HOST_EMIT_RELOC, HOST_CODE_MOVES);
            engine.share_meta_buf = mbuf;
            engine.share_code_buf = cbuf;
            engine.share_enabled = 1;
        } else {
            if (mbuf != MAP_FAILED) munmap(mbuf, SHARED_META_BYTES);
            if (cbuf != MAP_FAILED) munmap(cbuf, SHARED_CODE_BYTES);
        }
    }
    engine.count_exits = debug_option("ir-jit-exits") != NULL;
    engine.count_jit = engine.count_exits || debug_option("shadow-stats") != NULL;
    if (debug_option("shadow-stats") != NULL) (void)atexit(linux_cross_engine_keep);
    share_take();
}

static const char *jit_init(const LinuxEngineConfig *config) {
    engine.handler = config->handler;
    engine.safe_point = config->safe_point;
    engine.sent_signal = config->sent_signal;
    engine.cpu = config->model;
    engine.failed = config->failed;
    struct sigaction action = {.sa_sigaction = jit_on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, LINUX_KICK_SIGNAL);
    const int caught[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (size_t i = 0; i < sizeof(caught) / sizeof(caught[0]); ++i)
        if (sigaction(caught[i], &action, NULL)) return "cannot install IR JIT signal handlers";

    linux_cross_executor_init(config->processes);
    return NULL;
}

LinuxCrossSpace *linux_cross_space_new(LinuxAddressSpace *space) {
    LinuxCrossSpace *made = calloc(1, sizeof(*made));
    if (!made || cross_space_init(&made->shared, &space->memory) != 0) {
        free(made);
        return NULL;
    }
    made->space = space;
    return made;
}

void linux_cross_space_free(LinuxCrossSpace *space) {
    cross_space_destroy(&space->shared);
    free(space);
}

CrossSpace *linux_cross_space_shared(LinuxCrossSpace *space) { return &space->shared; }

static const char *jit_open(LinuxAddressSpace *space, LinuxEngineSpace **opened) {
    LinuxCrossSpace *esp = linux_cross_space_new(space);
    if (!esp) return "no memory for IR JIT space";
    if (engine.share_enabled && !guest_window_active(&space->window.view) && !space->arena_end &&
        space->low <= UINT64_C(0x180000000000) && space->high >= UINT64_C(0x400000000000)) {
        space->lib_hint_low = UINT64_C(0x180000000000);
        space->lib_hint_high = UINT64_C(0x380000000000);
    }
    exec_hooks_set(&space->memory, &cross_exec_hooks, &esp->shared);
    *opened = (LinuxEngineSpace *)(void *)esp;
    return NULL;
}

void linux_cross_thread_free(LinuxCrossThread *jt) {
    if (!jt) return;
    if (jt->core) cross_thread_free(jt->core);
    if (jt->arena && jt->arena != MAP_FAILED) munmap(jt->arena, jt->arena_cap);
    free(jt);
}

// A thread's part in `esp`: a copy of `parent`'s, as cross_thread_clone, or a new one.
static LinuxCrossThread *new_thread(LinuxCrossSpace *esp, const GuestCpuModel *cpu, const LinuxCrossThread *parent,
                                    const void *parent_regs, uint64_t stack, uint64_t tls) {
    size_t cap = engine.share_enabled ? PRIVATE_JIT_BYTES
                                       : (parent ? (4u * 1024u * 1024u) : (16u * 1024u * 1024u));
    void *arena = mmap(NULL, cap, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (arena == MAP_FAILED) return NULL;
    LinuxCrossThread *jt = calloc(1, sizeof(*jt));
    if (!jt) {
        munmap(arena, cap);
        return NULL;
    }
    *jt = (LinuxCrossThread){.arena = arena, .arena_cap = cap, .space = esp};
    jt->core = parent ? cross_thread_clone(parent->core, parent_regs, &esp->shared, cpu, &exec_ops, HOST_EMIT, arena,
                                           cap, stack, tls)
                      : cross_thread_new(&cross_guest_aarch64, &esp->shared, cpu, &exec_ops, HOST_EMIT, arena, cap);
    if (!jt->core) {
        linux_cross_thread_free(jt);
        return NULL;
    }
    if (engine.share_enabled) cross_thread_attach_share(jt->core, &engine.share);
    if (engine.count_exits) cross_thread_count_exits(jt->core, 1);
    return jt;
}

LinuxCrossThread *linux_cross_thread_new(LinuxCrossSpace *space, const GuestCpuModel *cpu) {
    return new_thread(space, cpu, NULL, NULL, 0, 0);
}

CrossThread *linux_cross_thread_core(LinuxCrossThread *thread) { return thread->core; }

void linux_cross_thread_ran(LinuxCrossThread *thread) {
    if (engine.count_jit) cross_thread_take_counts(thread->core, engine.counts);
}

static int jit_attach(LinuxGuestThread *thread, LinuxEngineSpace *engine_space, void *dispatch_top) {
    (void)dispatch_top;
    LinuxCrossSpace *esp = (LinuxCrossSpace *)(void *)engine_space;
    LinuxCrossThread *jt = jit_of(thread);
    int created = !jt;
    if (created && !(jt = new_thread(esp, engine.cpu, NULL, NULL, 0, thread->guest_fs))) return -LINUX_ENOMEM;
    int error = linux_thread_prepare(thread);
    if (error) {
        if (created) linux_cross_thread_free(jt);
        return error;
    }
    jt->space = esp;
    thread->engine_state = jt;
    return 0;
}

static void jit_exec(LinuxEngineSpace *engine_space) {
    cross_space_exec(&((LinuxCrossSpace *)(void *)engine_space)->shared);
}

static void jit_start(LinuxGuestThread *thread, const LinuxProgram *program, GuestContext *regs) {
    LinuxCrossThread *jt = jit_of(thread);
    const CrossGuest *guest = program->darwin_macho ? &cross_guest_aarch64_darwin : cross_guest(program->machine);
    if (cross_thread_start(jt->core, guest, program->entry, program->sp, thread->guest_fs, regs))
        engine.failed(thread);
#if !defined(__aarch64__)
    cross_thread_set_direct(jt->core, guest == &cross_guest_aarch64_darwin &&
                                          memory_is_direct(jt->space->space, jt->arena));
#endif
}

void linux_cross_engine_darwin_start(LinuxGuestThread *thread, const DarwinThreadStart *start) {
    _Alignas(64) uint64_t words[CROSS_CONTEXT_WORDS] = {0}; // its vector registers none: the CPU's stay
    GuestContext *regs = (GuestContext *)(void *)words;
    GuestAarch64Registers r = guest_aarch64_registers(regs);
    memcpy(r.x, start->registers, sizeof(start->registers));
    *r.sp = start->sp;
    *r.pc = start->pc;
    cross_thread_load_regs(jit_of(thread)->core, regs, start->tls);
}

static int jit_copy_thread(LinuxGuestThread *parent, LinuxGuestThread *child,
                               LinuxEngineSpace *engine_space, uint64_t stack) {
    LinuxCrossSpace *esp = (LinuxCrossSpace *)(void *)engine_space;
    LinuxCrossThread *pjt = jit_of(parent);
    const void *parent_regs = (parent && parent->task) ? parent->task->regs : NULL;
    // If parent's TLS changed via `MSR TPIDR_EL0` without a syscall, honor `child->guest_fs`
    // (which clone_thread set to `request.tls` on CLONE_SETTLS, or `parent->guest_fs` otherwise).
    LinuxCrossThread *jt = new_thread(esp, engine.cpu, pjt, parent_regs, stack, child->guest_fs);
    if (!jt) return -LINUX_ENOMEM;
    child->engine_state = jt;
    return 0;
}

static int jit_clone(LinuxGuestThread *parent, LinuxGuestThread *child, uint64_t stack) {
    return jit_copy_thread(parent, child, (LinuxEngineSpace *)(void *)jit_of(parent)->space, stack);
}

static int jit_fork(LinuxGuestThread *parent, LinuxGuestThread *child,
                        LinuxEngineSpace *engine_space, uint64_t stack) {
    cross_space_fork(&((LinuxCrossSpace *)(void *)engine_space)->shared, &jit_of(parent)->space->shared);
    return jit_copy_thread(parent, child, engine_space, stack);
}

static void jit_close(LinuxEngineSpace *engine_space) {
    LinuxCrossSpace *esp = (LinuxCrossSpace *)(void *)engine_space;
    if (esp->space->memory.exec_backend == &esp->shared) exec_hooks_set(&esp->space->memory, NULL, NULL);
    linux_cross_space_free(esp);
}

// CrossRunHost, of a LinuxGuestThread. The worker keeps the TLS a program may change without a system
// call (MSR TPIDR_EL0) in guest_fs while the thread is in the kernel.
static int jit_kicked(void *context) { return atomic_load(&((LinuxGuestThread *)context)->interrupted); }

static void jit_safe_point(void *context, GuestContext *regs, const KernelGuestFault *fault) {
    LinuxGuestThread *thread = context;
    CrossThread *core = jit_of(thread)->core;
    thread->guest_fs = cross_thread_get_tls(core);
    engine.safe_point(thread, regs, fault);
    cross_thread_set_tls(core, thread->guest_fs);
}

static void jit_syscall(void *context, GuestSyscall *call) {
    LinuxGuestThread *thread = context;
    CrossThread *core = jit_of(thread)->core;
    thread->guest_fs = cross_thread_get_tls(core);
    engine.handler(thread, call);
    cross_thread_set_tls(core, thread->guest_fs);
}

__attribute__((noreturn)) static void jit_failed(void *context) {
    engine.failed(context);
    abort();
}

static void jit_ran(void *context) { linux_cross_thread_ran(jit_of(context)); }

static _Noreturn void jit_resume(LinuxGuestThread *thread) {
    static const CrossRunHost host = {
        .interrupted = jit_kicked, .safe_point = jit_safe_point, .syscall = jit_syscall, .failed = jit_failed,
        .ran = jit_ran};
#if !defined(__aarch64__)
    running.code = (uintptr_t)jit_of(thread)->arena;
    running.bytes = jit_of(thread)->arena_cap;
#endif
    cross_thread_run(jit_of(thread)->core, thread->task, &host, thread);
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
    linux_cross_thread_free(jit_of(thread));
    thread->engine_state = NULL;
}

static void jit_forget(LinuxGuestThread *thread) {
    linux_thread_forget(thread);
    linux_cross_thread_free(jit_of(thread));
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
    LinuxCrossThread *jt = jit_of(thread);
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
    {"no-direct-mmu", NULL, "ARM programs: a Darwin program's loads and stores go through the software TLB"},
    {"shadow-stats", NULL, "ARM programs: what the translator did, as the instance ends"},
    {"no-translation-cache", NULL, "ARM programs: take no translations of earlier runs, and keep none"},
    {"translation-cache-limit", "BYTES", "ARM programs: the most bytes of translations kept between runs"},
    {"ir-jit-exits", NULL, "ARM programs: how the translations' blocks left, as each process ends"},
    {NULL, NULL, NULL},
};
