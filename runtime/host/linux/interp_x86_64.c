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
// anew (no write watches; arch/ir/ir_cache.h). The comparison is left out while the mappings have
// not changed (core's exec_invalidate, which this engine counts) for code no store can reach. A
// kick is seen between blocks: every block, a REP string instruction's iteration included, ends
// at most after X86_LIFT_MAX_INSNS instructions.
//
// The x87 is the front end's (arch/x86_64/x87.h): its state is in X86CpuState.fx, so signal frames,
// ptrace and sigreturn see and set it as they do the SSE registers, and #MF is a SIGFPE at the next
// waiting x87 instruction.
//
// What it does not do: MMX and what else the front end does not lift (SIGILL, refactor/37-ir.md
// section 6); guest windows; snapshots (restore fails, and LinuxEngine.restore is the only way in);
// sharing translations between processes; the guest's single-step (TF).

#include "engine.h"
#include "syscall_filter.h"
#include "../../arch/x86_64/cpu_state.h"
#include "../../arch/x86_64/lift.h"
#include "../../arch/ir/ir_cache.h"
#include "../../arch/x86_64/insn_isa.h"
#include "../../core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/mm/mm.h"
#include "core/task/clock.h"
#include "core/task/exec_hooks.h"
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
#include <cpuid.h>
#include <asm/prctl.h>

enum {
    CACHE_BITS = 16, // a thread keeps 2^16 blocks, by guest address
    USER_CS = 0x33,
    USER_SS = 0x2b,
};

struct LinuxEngineSpace {
    LinuxAddressSpace *space;
    _Atomic uint64_t generation; // the changes of its mappings (exec_invalidate), for the blocks kept
};

typedef struct {
    X86CpuState s;
    _Alignas(64) unsigned char xsave[X86_CPU_XSAVE_BYTES];
    IrInterp interp;
    IrCache cache;
    LinuxGuestThread *thread;
    LinuxEngineSpace *space;
    // A host fault while the interpreter runs a block goes back to the thread's loop.
    sigjmp_buf jump;
    const IrBlock *running; // the block the interpreter runs, or NULL
    uint64_t blocks, insns; // --debug interp-stats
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

// This CPU's CPUID, which guest_cpu_x86_cpuid then holds to the guest's model.
static void host_cpuid(void *ctx, uint32_t leaf, uint32_t subleaf, uint32_t regs[4]) {
    (void)ctx;
    unsigned a, b, c, d;
    __cpuid_count(leaf, subleaf, a, b, c, d);
    regs[0] = a, regs[1] = b, regs[2] = c, regs[3] = d;
}

static uint64_t read_tsc(void *ctx) {
    (void)ctx;
    if (!engine.emulate_tsc) {
        _mm_lfence();
        return __rdtsc();
    }
    // The guest's clock, with the instance's offset (core/task/clock.h), as the shadow engine's.
    return (uint64_t)kernel_clock_monotonic_ns();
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
    size_t n = guest_memory_piece_prefix(&space->memory, (GuestAddress){pc}, max, GUEST_EXEC);
    if (n) guest_memory_read(&space->memory, pc, out, n);
    if (lock) linux_memory_read_unlock(space);
    return n;
}

static size_t fetch(void *ctx, uint64_t pc, unsigned char *out, size_t max) {
    return read_code(((InterpThread *)ctx)->space->space, pc, out, max);
}

// Whether the `len` bytes of executable guest memory at `pc` are `code`, under the memory's read lock.
static int same_code(void *ctx, uint64_t pc, const unsigned char *code, size_t len) {
    LinuxAddressSpace *space = ((InterpThread *)ctx)->space->space;
    int lock = !holds_memory();
    if (lock) linux_memory_read_lock(space);
    int same = guest_memory_piece_prefix(&space->memory, (GuestAddress){pc}, len, GUEST_EXEC) == len &&
               !memcmp(guest_memory_data(&space->memory, pc), code, len);
    if (lock) linux_memory_read_unlock(space);
    return same;
}

// Whether a store can change code at [pc, pc + len) without an munmap, mmap or mprotect: it is
// writable, or another view of it may be (a shared mapping), or it is not a mapping's at all.
static int writable(void *ctx, uint64_t pc, size_t len) {
    LinuxAddressSpace *space = ((InterpThread *)ctx)->space->space;
    int lock = !holds_memory(), result = 0;
    if (lock) linux_memory_read_lock(space);
    const GuestMemory *memory = &space->memory;
    for (uint64_t at = pc & ~(uint64_t)(X86_LIFT_PAGE - 1); at < pc + len && !result; at += X86_LIFT_PAGE) {
        size_t index;
        result = !mm_find_region(memory, at < pc ? pc : at, &index) ||
                 (guest_region_at(memory, index)->permissions & (GUEST_WRITE | GUEST_SHARED));
    }
    if (lock) linux_memory_read_unlock(space);
    return result;
}

static int lift(IrCodeCopy *code, IrBlock *b, uint64_t pc) {
    X86LiftSource source = {code, ir_code_fetch};
    X86LiftOptions options = {.policy = &engine.isa, .superblock = 1, .writable = ir_code_writable};
    return x86_lift_block(b, pc, &source, &options);
}

// The block at `pc`, kept while its code is unchanged (arch/ir/ir_cache.h). NULL when there is
// no memory for one.
static const IrInterpCode *block_at(InterpThread *it, uint64_t pc) {
    const IrCacheHost host = {it, &x86_ir_guest, fetch, same_code, lift, &it->space->generation, writable,
                              (uint64_t)(uintptr_t)it, NULL}; // its own cache: one asker; x86 code is coherent
    return ir_cache_block(&it->cache, &host, pc);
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
        // The CPU's own P bit: clear for a page of no access, and for one nobody touched yet.
        int present = (int)(((const ucontext_t *)context)->uc_mcontext.gregs[REG_ERR] & 1);
        it->fault = signal == SIGBUS ? IR_FAULT_BUS
                    : info->si_code != SEGV_ACCERR ? IR_FAULT_MAPERR : present ? IR_FAULT_ACCERR : IR_FAULT_NO_ACCESS;
        it->fault_address = (uint64_t)(uintptr_t)info->si_addr;
        siglongjmp(it->jump, 1);
    }
    // Not the guest's: the process ends with the signal, once this handler returns.
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    sigaction(signal, &action, NULL);
    linux_signal_self(signal); // not raise(): tkill is on neither filter (syscall_filter.h)
}

// ---- Safe points and system calls ----------------------------------------------------------------

static void worker_context(InterpThread *it, GuestContext *regs) {
    *regs = (GuestContext){.xsave = it->xsave, .xsave_size = sizeof it->xsave,
                           .xsave_features = x86_cpu_xsave_features(&engine.cpu, sizeof it->xsave),
                           .cs = USER_CS, .ss = USER_SS};
    memset(it->xsave + 512, 0, 64);
    x86_cpu_state_save(&it->s, regs);
    it->thread->guest_fs = it->s.fs_base;
}

static void engine_context(InterpThread *it, const GuestContext *regs) {
    x86_cpu_state_load(&it->s, regs);
    x86_cpu_thread_tls(&it->s, it->thread->guest_fs);
}

static void safe_point(InterpThread *it, const KernelGuestFault *fault) {
    GuestContext regs;
    worker_context(it, &regs);
    if (fault) x86_cpu_trap_context(&it->s, &regs);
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
                (unsigned long long)it->blocks, (unsigned long long)it->insns, (unsigned long long)it->cache.lifts,
                (unsigned long long)it->cache.changed);
    engine.handler(it->thread, &call);
    engine_context(it, &regs);
}

// ---- The engine ----------------------------------------------------------------------------------

static const char *interp_init(const LinuxEngineConfig *config) {
    engine.handler = config->handler;
    engine.safe_point = config->safe_point;
    engine.sent_signal = config->sent_signal;
    engine.cpu = config->insn_policy.cpu;
    // The interpreter has every instruction of x86-64-v3-crypto (refactor/37-ir.md section 5.2): it
    // holds the guest to its model, whatever this host has.
    GuestCpuModel executes;
    if (guest_cpu_model_init(&executes, GUEST_X86_64, GUEST_CPU_X86_64_V3_CRYPTO, NULL, NULL) ||
        engine.cpu.baseline == GUEST_CPU_HOST || guest_cpu_model_check(&engine.cpu, &executes, NULL, NULL))
        return "the interpreter runs a named baseline up to x86-64-v3-crypto: add --cpu x86-64-v3-crypto";
    guest_isa_policy_init(&engine.isa, &engine.cpu, &executes, &x86_isa_translator);
    engine.print_stats = debug_option("interp-stats") != NULL;
    engine.emulate_tsc = config->insn_policy.actions[X86_INSN_RDTSC] != X86_INSN_RUN;
    engine.env = (X86CpuEnv){.cpu = &engine.cpu, .host_cpuid = host_cpuid, .tsc = read_tsc};
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, LINUX_KICK_SIGNAL);
    const int caught[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (size_t i = 0; i < sizeof(caught) / sizeof(caught[0]); ++i)
        if (sigaction(caught[i], &action, NULL)) return "cannot install the engine's signal handlers";
    return NULL;
}

// Core changed what is mapped, or its permissions (core/task/exec_hooks.h): the kept blocks are
// compared with their code again before they run (arch/ir/ir_cache.h).
static void invalidate(void *backend, uint64_t start, size_t size) {
    (void)start, (void)size;
    atomic_fetch_add_explicit(&((LinuxEngineSpace *)backend)->generation, 1, memory_order_release);
}

static void no_op(void *backend) { (void)backend; }

static const ExecHooks exec_hooks = {.invalidate = invalidate, .host_block = no_op, .host_unblock = no_op};

static const char *interp_open(LinuxAddressSpace *space, LinuxEngineSpace **opened) {
    if (guest_window_active(&space->window.view)) return "the interpreter runs guests at their own addresses, in no guest window";
    LinuxEngineSpace *own = calloc(1, sizeof(*own));
    if (!own) return "no memory for the interpreter";
    own->space = space;
    exec_hooks_set(&space->memory, &exec_hooks, own);
    *opened = own;
    return NULL;
}

static InterpThread *new_thread(void) {
    InterpThread *it = aligned_alloc(64, (sizeof(InterpThread) + 63) & ~(size_t)63);
    if (!it) return NULL;
    memset(it, 0, sizeof(*it));
    if (ir_cache_init(&it->cache, CACHE_BITS, 0)) {
        free(it);
        return NULL;
    }
    ir_interp_init(&it->interp);
    x86_cpu_state_init(&it->s, &engine.env);
    return it;
}

static void free_thread(InterpThread *it) {
    if (!it) return;
    ir_cache_destroy(&it->cache);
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
    invalidate(space, 0, 0); // kept blocks are checked against the code before they run
}

static void interp_start(LinuxGuestThread *thread, const LinuxProgram *program, GuestContext *regs) {
    InterpThread *it = of(thread);
    x86_cpu_state_init(&it->s, &engine.env);
    it->s.rip = program->entry;
    it->s.gpr[X86_RSP] = program->sp;
    x86_cpu_thread_tls(&it->s, thread->guest_fs);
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
    x86_cpu_thread_tls(&it->s, child->guest_fs);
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
static void interp_close(LinuxEngineSpace *space) {
    if (space->space->memory.exec_backend == space) exec_hooks_set(&space->space->memory, NULL, NULL);
    free(space);
}

static _Noreturn void interp_resume(LinuxGuestThread *thread) {
    InterpThread *it = of(thread);
    const IrMemory memory = {it, 0, it->space->space->high, memory_outside, memory_outside_write, NULL};
    if (sigsetjmp(it->jump, 1)) { // a host fault in the block: the guest's, where the access was
        IrExit exit;
        const IrBlock *b = it->running;
        it->running = NULL;
        ir_interp_abandon(&it->interp, b, &it->s, it->fault, it->fault_address, &exit);
        x86_cpu_exit(&it->s, &exit);
        KernelGuestFault fault = {.signal = (int)it->s.exit_info[0], .code = (int32_t)it->s.exit_info[1],
                                  .address = it->s.exit_info[2], .precise = 1};
        safe_point(it, &fault);
    }
    for (;;) {
        if (atomic_load(&thread->interrupted)) safe_point(it, NULL);
        const IrInterpCode *code = block_at(it, it->s.rip);
        if (!code) {
            fprintf(stderr, "vmia: no memory for the interpreter's block at %#llx\n", (unsigned long long)it->s.rip);
            abort();
        }
        it->running = code->block;
        ++it->blocks;
        IrExit exit;
        int kind = ir_interp_exec(&it->interp, code, &it->s, &memory, &exit);
        if (kind == 0) {
            // The instructions that ran: up to the one it left at, which ran too when it went on.
            it->insns += exit.insn + (exit.kind == IR_EXIT_JUMP || exit.kind == IR_EXIT_SYSCALL);
            kind = x86_cpu_exit(&it->s, &exit);
        }
        it->running = NULL;
        if (kind == X86_EXIT_SYSCALL) {
            system_call(it);
        } else if (kind == X86_EXIT_TRAP) {
            if (x86_cpu_fetch_faulted(&it->s)) {
                LinuxAddressSpace *space = it->space->space;
                int lock = !holds_memory();
                if (lock) linux_memory_read_lock(space);
                x86_cpu_fetch_fault(&it->s, guest_memory_access_at(&space->memory, it->s.exit_info[2]));
                if (lock) linux_memory_read_unlock(space);
            }
            if (engine.print_stats && it->s.exit_info[0] == SIGILL) { // which instruction the interpreter lacks
                unsigned char bytes[15];
                size_t n = read_code(it->space->space, it->s.rip, bytes, sizeof bytes);
                fprintf(stderr, "vmia-interp: SIGILL at %#llx:", (unsigned long long)it->s.rip);
                for (size_t i = 0; i < n; ++i) fprintf(stderr, " %02x", bytes[i]);
                fprintf(stderr, "\n");
            }
            KernelGuestFault fault = {.signal = (int)it->s.exit_info[0], .code = (int32_t)it->s.exit_info[1],
                                  .address = it->s.exit_info[2], .precise = 1};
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
    case ARCH_SET_FS: x86_cpu_set_base(&it->s, 4, thread->guest_fs = argument); return 0;
    case ARCH_SET_GS: x86_cpu_set_base(&it->s, 5, argument); return 0;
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
