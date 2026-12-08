// The interpreter engine of the Linux x86-64 worker (host/linux/engine.h, linux_interp_engine;
// --debug interp): guest code runs through the IR's x86-64 front end and its interpreter
// (arch/x86_64/lift.h, arch/ir/ir_interp.h; refactor/37-ir.md), the code the WebAssembly worker runs
// (refactor/34-wasm.md, M2), so that it runs real programs here, next to the shadow engine and the
// native run, where both can be compared.
//
// Guest memory is at the guest's own addresses: the interpreter reaches [low, high) of the space
// directly (IrMemory's direct path), and a host fault there ends the block where the access was
// (ir_interp_abandon) and becomes the guest's signal. Code is read under the memory's read lock
// from executable guest memory only, and a block is kept with the bytes it was made from: it runs
// again only while they are the same, so code that is written, unmapped or mapped again is lifted
// anew (no write watches). A kick is seen between blocks: every block, a REP string instruction's
// iteration included, ends at most after X86_LIFT_MAX_INSNS instructions.
//
// The x87 is the front end's (arch/x86_64/x87.h): its state is in X86CpuState.fx, so signal frames,
// ptrace and sigreturn see and set it as they do the SSE registers, and #MF is a SIGFPE at the next
// waiting x87 instruction.
//
// What it does not do: MMX and what else the front end does not lift (SIGILL, refactor/37-ir.md
// section 6); guest windows; snapshots (restore fails, and LinuxEngine.restore is the only way in);
// sharing translations between processes; the guest's single-step (TF).

#include "engine.h"
#include "../../arch/x86_64/cpu_state.h"
#include "../../arch/x86_64/lift.h"
#include "../../arch/x86_64/insn_isa.h"
#include "../../core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/task/task.h"

#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ucontext.h>
#include <x86intrin.h>
#include <asm/prctl.h>

enum {
    CACHE_SLOTS = 1 << 16, // blocks a thread keeps, by guest address (block_at's hash)
    XSAVE_BYTES = 512 + 64, // the legacy area and the XSAVE header: x87 and SSE
    XSAVE_X87_SSE = 3,
    USER_CS = 0x33,
    USER_SS = 0x2b,
};

struct LinuxEngineSpace {
    LinuxAddressSpace *space;
};

typedef struct {
    uint64_t pc;         // 0: empty
    uint32_t len;        // guest bytes, as `code` holds them
    unsigned char *code;
    IrBlock block;
    int made;            // block was initialized
} CachedBlock;

typedef struct {
    X86CpuState s;
    _Alignas(64) unsigned char xsave[XSAVE_BYTES];
    IrInterp interp;
    CachedBlock *cache;
    LinuxGuestThread *thread;
    LinuxEngineSpace *space;
    // A host fault while the interpreter runs a block goes back to the thread's loop.
    sigjmp_buf jump;
    const IrBlock *running; // the block the interpreter runs, or NULL
    uint64_t blocks, insns, lifts, changed; // --debug interp-stats
    int fault;              // IrFault, set before the jump
    uint64_t fault_address;
} InterpThread;

static struct {
    LinuxSyscallHandler handler;
    LinuxSafePoint safe_point;
    void (*sent_signal)(int signal, siginfo_t *info, void *context);
    GuestCpuModel cpu;
    GuestIsaPolicy isa;
    int emulate_tsc; // RDTSC reads the guest's monotonic nanoseconds (the insn policy emulates it)
    X86CpuEnv env;
    int print_stats; // --debug interp-stats
} engine;

const DebugOptionInfo linux_interp_debug_options[] = {
    {"interp", NULL, "run guest code with the IR's interpreter (refactor/37-ir.md), not the shadow engine"},
    {"interp-stats", NULL, "print the interpreter's counters when a process ends"},
    {NULL, NULL, NULL},
};

static InterpThread *of(LinuxGuestThread *thread) { return thread ? (InterpThread *)thread->engine_state : NULL; }

// ---- What the guest's helpers ask of the host ----------------------------------------------------

static uint64_t read_tsc(void *ctx) {
    (void)ctx;
    if (!engine.emulate_tsc) {
        _mm_lfence();
        return __rdtsc();
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}

// ---- Code ----------------------------------------------------------------------------------------

// Whether the thread holds the memory lock already (a read lock again would be out of order):
// as the shadow engine's holds_memory.
static int holds_memory(void) {
    const KernelTask *task = kernel_current;
    return task && (task->locks_held & KERNEL_HELD_MEMORY);
}

// Up to `max` bytes of executable guest memory at `pc` into `out`, under the memory's read lock.
static size_t read_code(LinuxAddressSpace *space, uint64_t pc, unsigned char *out, size_t max) {
    int lock = !holds_memory();
    if (lock) linux_memory_read_lock(space);
    size_t n = guest_memory_prefix(&space->memory, (GuestAddress){pc}, max, GUEST_EXEC);
    if (n) memcpy(out, guest_memory_data(&space->memory, pc), n);
    if (lock) linux_memory_read_unlock(space);
    return n;
}

static size_t fetch(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    return read_code(((InterpThread *)ctx)->space->space, pc, out, max);
}

// Whether `cached` was made from the code at its address as it is now.
static int still_valid(InterpThread *it, const CachedBlock *cached) {
    unsigned char now[X86_LIFT_PAGE + 16];
    if (cached->len > sizeof now) return 0;
    return read_code(it->space->space, cached->pc, now, cached->len) == cached->len && !memcmp(now, cached->code, cached->len);
}

// The block at `pc`: the kept one when its code is unchanged, else one lifted now. NULL when there
// is no memory for one.
static const IrBlock *block_at(InterpThread *it, uint64_t pc) {
    CachedBlock *c = &it->cache[(pc * UINT64_C(0x9e3779b97f4a7c15)) >> 48]; // CACHE_SLOTS = 2^16
    if (c->pc == pc && c->made) {
        if (still_valid(it, c)) return &c->block;
        ++it->changed;
    }
    ++it->lifts;
    if (!c->made) {
        ir_block_init(&c->block, &x86_ir_guest);
        c->made = 1;
    }
    c->pc = 0;
    X86LiftSource source = {it, fetch};
    X86LiftOptions options = {&engine.isa, 0, 0};
    if (x86_lift_block(&c->block, pc, &source, &options)) return NULL;
    unsigned char *code = realloc(c->code, c->block.len ? c->block.len : 1);
    if (!code) return NULL;
    c->code = code;
    // The bytes as the block was made from them: a block that ends in a fetch trap covers fewer
    // than it read, and is compared over what it covers.
    c->len = (uint32_t)read_code(it->space->space, pc, c->code, c->block.len);
    if (c->len != c->block.len) return &c->block; // run once, kept for nothing
    c->pc = pc;
    return &c->block;
}

static void drop_cache(InterpThread *it) {
    if (!it->cache) return;
    for (size_t i = 0; i < CACHE_SLOTS; ++i) {
        if (it->cache[i].made) ir_block_destroy(&it->cache[i].block);
        free(it->cache[i].code);
    }
    free(it->cache);
    it->cache = NULL;
}

// ---- Guest memory --------------------------------------------------------------------------------

// Outside the direct path ([0, high)): nothing of the guest's is there.
static int memory_outside(void *ctx, uint64_t addr, void *out, size_t size) {
    (void)ctx, (void)addr, (void)out, (void)size;
    return IR_FAULT_MAPERR;
}
static int memory_outside_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    (void)ctx, (void)addr, (void)in, (void)size;
    return IR_FAULT_MAPERR;
}

static void on_fault(int signal, siginfo_t *info, void *context) {
    if (info->si_code <= 0 && engine.sent_signal) { // kill, tkill, sigqueue: not a fault
        engine.sent_signal(signal, info, context);
        return;
    }
    InterpThread *it = of(linux_thread_current());
    if (it && it->running && (signal == SIGSEGV || signal == SIGBUS)) {
        it->fault = signal == SIGBUS ? IR_FAULT_BUS : info->si_code == SEGV_ACCERR ? IR_FAULT_ACCERR : IR_FAULT_MAPERR;
        it->fault_address = (uint64_t)(uintptr_t)info->si_addr;
        siglongjmp(it->jump, 1);
    }
    // Not the guest's: the process ends with the signal, once this handler returns.
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    sigaction(signal, &action, NULL);
    raise(signal);
}

// ---- Safe points and system calls ----------------------------------------------------------------

static void worker_context(InterpThread *it, GuestContext *regs) {
    *regs = (GuestContext){.xsave = it->xsave, .xsave_size = sizeof it->xsave, .xsave_features = XSAVE_X87_SSE,
                           .cs = USER_CS, .ss = USER_SS};
    memset(it->xsave + 512, 0, 64);
    x86_cpu_state_save(&it->s, regs);
    it->thread->guest_fs = it->s.fs_base;
}

static void engine_context(InterpThread *it, const GuestContext *regs) {
    x86_cpu_state_load(&it->s, regs);
    it->s.fs_base = it->thread->guest_fs;
}

static void safe_point(InterpThread *it, const KernelGuestFault *fault) {
    GuestContext regs;
    worker_context(it, &regs);
    if (fault) {
        regs.trapno = it->s.exit_info[3] & 0xffffffffu;
        regs.error = it->s.exit_info[3] >> 32;
        regs.cr2 = fault->signal == SIGSEGV || fault->signal == SIGBUS ? fault->address : 0;
    }
    engine.safe_point(it->thread, &regs, fault);
    engine_context(it, &regs);
}

static void system_call(InterpThread *it) {
    GuestContext regs;
    worker_context(it, &regs);
    const uint64_t *g = it->s.gpr;
    GuestSyscall call = {
        .number = g[X86_RAX],
        .args = {g[X86_RDI], g[X86_RSI], g[X86_RDX], g[10], g[8], g[9]},
        .regs = &regs,
    };
    if (engine.print_stats && call.number == 231) // exit_group
        fprintf(stderr, "vmia-interp: %llu blocks, %llu instructions, %llu lifts, %llu of them of changed code\n",
                (unsigned long long)it->blocks, (unsigned long long)it->insns, (unsigned long long)it->lifts,
                (unsigned long long)it->changed);
    engine.handler(it->thread, &call);
    engine_context(it, &regs);
}

// ---- The engine ----------------------------------------------------------------------------------

static const char *interp_init(const LinuxEngineConfig *config) {
    engine.handler = config->handler;
    engine.safe_point = config->safe_point;
    engine.sent_signal = config->sent_signal;
    engine.cpu = config->insn_policy.cpu;
    if (engine.cpu.baseline != GUEST_CPU_X86_64_V1 && engine.cpu.baseline != GUEST_CPU_X86_64_V2)
        return "the interpreter runs x86-64-v2 at most: add --cpu x86-64-v2";
    // The interpreter has every instruction of the guest's model (up to x86-64-v2): it holds the
    // guest to its model, whatever this host has.
    guest_isa_policy_init(&engine.isa, &engine.cpu, &engine.cpu, &x86_isa_translator);
    engine.print_stats = debug_option("interp-stats") != NULL;
    engine.emulate_tsc = config->insn_policy.actions[X86_INSN_RDTSC] != X86_INSN_RUN;
    engine.env = (X86CpuEnv){.cpu = &engine.cpu, .tsc = read_tsc};
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, LINUX_KICK_SIGNAL);
    const int caught[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (size_t i = 0; i < sizeof(caught) / sizeof(caught[0]); ++i)
        if (sigaction(caught[i], &action, NULL)) return "cannot install the engine's signal handlers";
    return NULL;
}

static const char *interp_open(LinuxAddressSpace *space, LinuxEngineSpace **opened) {
    if (guest_window_active(&space->window.view)) return "the interpreter runs guests at their own addresses, in no guest window";
    LinuxEngineSpace *own = calloc(1, sizeof(*own));
    if (!own) return "no memory for the interpreter";
    own->space = space;
    *opened = own;
    return NULL;
}

static InterpThread *new_thread(void) {
    InterpThread *it = aligned_alloc(64, (sizeof(InterpThread) + 63) & ~(size_t)63);
    if (!it) return NULL;
    memset(it, 0, sizeof(*it));
    if (!(it->cache = calloc(CACHE_SLOTS, sizeof(CachedBlock)))) {
        free(it);
        return NULL;
    }
    ir_interp_init(&it->interp);
    x86_cpu_state_init(&it->s, &engine.env);
    return it;
}

static void free_thread(InterpThread *it) {
    if (!it) return;
    drop_cache(it);
    ir_interp_destroy(&it->interp);
    free(it);
}

static int interp_attach(LinuxGuestThread *thread, LinuxEngineSpace *space, void *dispatch_top) {
    (void)dispatch_top; // the engine runs on the stack resume is called on, the dispatch stack
    InterpThread *it = of(thread);
    int created = !it;
    if (created && !(it = new_thread())) return -LINUX_ENOMEM;
    int error = linux_thread_prepare(thread);
    if (error) {
        if (created) free_thread(it);
        return error;
    }
    it->thread = thread;
    it->space = space;
    thread->engine_state = it;
    return 0;
}

static void interp_exec(LinuxEngineSpace *space) {
    (void)space; // kept blocks are checked against the code before they run
}

static void interp_start(LinuxGuestThread *thread, const LinuxProgram *program, GuestContext *regs) {
    InterpThread *it = of(thread);
    x86_cpu_state_init(&it->s, &engine.env);
    it->s.rip = program->entry;
    it->s.gpr[X86_RSP] = program->sp;
    it->s.fs_base = thread->guest_fs;
    if (regs) worker_context(it, regs);
}

// The child of a clone or a fork in this host process: the parent's registers, with the call
// returning 0, on `stack` (the parent's when 0), in `space`.
static int copy_thread(LinuxGuestThread *parent, LinuxGuestThread *child, LinuxEngineSpace *space, uint64_t stack) {
    InterpThread *it = new_thread();
    if (!it) return -LINUX_ENOMEM;
    it->s = of(parent)->s;
    it->s.gpr[X86_RAX] = 0;
    if (stack) it->s.gpr[X86_RSP] = stack;
    it->s.fs_base = child->guest_fs;
    it->thread = child;
    it->space = space;
    child->engine_state = it;
    return 0;
}

static int interp_clone(LinuxGuestThread *parent, LinuxGuestThread *child, uint64_t stack) {
    return copy_thread(parent, child, of(parent)->space, stack);
}

static int interp_fork(LinuxGuestThread *parent, LinuxGuestThread *child, LinuxEngineSpace *space, uint64_t stack) {
    return copy_thread(parent, child, space, stack);
}

// The space keeps nothing of its own: each thread's blocks are its own (detach frees them).
static void interp_close(LinuxEngineSpace *space) { free(space); }

static _Noreturn void interp_resume(LinuxGuestThread *thread) {
    InterpThread *it = of(thread);
    const IrMemory memory = {it, 0, it->space->space->high, memory_outside, memory_outside_write};
    if (sigsetjmp(it->jump, 1)) { // a host fault in the block: the guest's, where the access was
        IrExit exit;
        const IrBlock *b = it->running;
        it->running = NULL;
        ir_interp_abandon(&it->interp, b, &it->s, it->fault, it->fault_address, &exit);
        x86_cpu_exit(&it->s, &exit);
        KernelGuestFault fault = {(int)it->s.exit_info[0], (int32_t)it->s.exit_info[1], it->s.exit_info[2], 1};
        safe_point(it, &fault);
    }
    for (;;) {
        if (atomic_load(&thread->interrupted)) safe_point(it, NULL);
        const IrBlock *b = block_at(it, it->s.rip);
        if (!b) {
            fprintf(stderr, "vmia: no memory for the interpreter's block at %#llx\n", (unsigned long long)it->s.rip);
            abort();
        }
        it->running = b;
        ++it->blocks;
        it->insns += b->ninsns;
        int kind = x86_cpu_run_block(&it->s, &it->interp, b, &memory);
        it->running = NULL;
        if (kind == X86_EXIT_SYSCALL) {
            system_call(it);
        } else if (kind == X86_EXIT_TRAP) {
            if (engine.print_stats && it->s.exit_info[0] == SIGILL) { // which instruction the interpreter lacks
                unsigned char code[15];
                size_t n = read_code(it->space->space, it->s.rip, code, sizeof code);
                fprintf(stderr, "vmia-interp: SIGILL at %#llx:", (unsigned long long)it->s.rip);
                for (size_t i = 0; i < n; ++i) fprintf(stderr, " %02x", code[i]);
                fprintf(stderr, "\n");
            }
            KernelGuestFault fault = {(int)it->s.exit_info[0], (int32_t)it->s.exit_info[1], it->s.exit_info[2], 1};
            safe_point(it, &fault);
        } else if (kind < 0) {
            fprintf(stderr, "vmia: no memory for the interpreter\n");
            abort();
        }
    }
}

static int interp_restore(LinuxGuestThread *thread, const unsigned char *record, size_t size) {
    (void)thread, (void)record, (void)size;
    return -LINUX_ENOTSUP;
}

static void interp_detach(LinuxGuestThread *thread) {
    linux_thread_release(thread);
    free_thread(of(thread));
    thread->engine_state = NULL;
}

static void interp_forget(LinuxGuestThread *thread) {
    linux_thread_forget(thread);
    free_thread(of(thread));
    thread->engine_state = NULL;
}

static void interp_kick(LinuxGuestThread *thread) {
    atomic_store(&thread->interrupted, 1);
    linux_thread_kick(thread);
}

static void interp_interrupted(LinuxGuestThread *thread, void *context) {
    (void)thread, (void)context; // the loop looks at thread->interrupted between blocks
}

static int64_t interp_arch_prctl(LinuxGuestThread *thread, uint64_t code, uint64_t argument) {
    InterpThread *it = of(thread);
    switch (code) {
    case ARCH_SET_FS: it->s.fs_base = thread->guest_fs = argument; return 0;
    case ARCH_SET_GS: it->s.gs_base = argument; return 0;
    case ARCH_GET_FS: case ARCH_GET_GS: {
        uint64_t value = code == ARCH_GET_FS ? it->s.fs_base : it->s.gs_base;
        return guest_copy_out(&it->space->space->memory, argument, &value, sizeof value) ? -LINUX_EFAULT : 0;
    }
    default: return -LINUX_EINVAL;
    }
}

static void interp_thread_bases(LinuxGuestThread *thread, int set, uint64_t base[2]) {
    InterpThread *it = of(thread);
    if (set) {
        it->s.fs_base = thread->guest_fs = base[0];
        it->s.gs_base = base[1];
    } else {
        base[0] = it->s.fs_base;
        base[1] = it->s.gs_base;
    }
}

const LinuxEngine linux_interp_engine = {
    .name = "x86-64 interpreter",
    .init = interp_init,
    .open = interp_open,
    .attach = interp_attach,
    .exec = interp_exec,
    .start = interp_start,
    .clone = interp_clone,
    .fork = interp_fork,
    .close = interp_close,
    .resume = interp_resume,
    .restore = interp_restore,
    .detach = interp_detach,
    .forget = interp_forget,
    .kick = interp_kick,
    .interrupted = interp_interrupted,
    .arch_prctl = interp_arch_prctl,
    .thread_bases = interp_thread_bases,
};
