#ifndef ELF_RUNTIME_RECOMPILER_EMITTED_H
#define ELF_RUNTIME_RECOMPILER_EMITTED_H

// What the C that the recompiler emits (emit_c.h) includes, and its contract with whoever runs it
// (refactor/63-recompiler.md, section 0.3). The operations compute what arch/ir/ir_ops.h says, the
// same definitions the IR's interpreter runs.
//
// An emitted function runs guest code from a block of it until the guest leaves the function, and
// says how in an IrExit, as the interpreter does for one block (arch/ir/ir_interp.h): the guest
// goes on at exit.pc (which is not a block of the function), or makes a system call, traps, or
// an access failed. The guest state's program counter is written whenever it leaves.

#include "../arch/ir/ir_interp.h"
#include "../arch/ir/ir_ops.h"

#include <stdint.h>
#include <string.h>

// Where emitted code runs: the guest's state (its front end's structure, IrGuest) and its memory,
// one linear window: guest address a, below `limit`, is the host byte at a + delta.
//
// A direct call of the guest's: emitted code asks `resolve` for the code of the function entered at
// `target` (the guest goes on at `ret` when it returns) and calls it, the state whole in `state`
// as when it leaves; with no answer (or no resolve) it leaves with the call as before. When the
// callee has left, the caller goes on only if it left with a jump to `ret`: whatever else it did
// (a system call, a fault, a jump elsewhere) is the caller's way of leaving too. Nothing is assumed
// of the callee. `depth` is how many such calls are open, for whoever answers to bound the host's
// stack; `budget` and `ctx` are that one's own.
typedef struct RcEnv RcEnv;

// What emitted code seldom does, in one place rather than wherever it is written.
#if defined(__GNUC__)
#define RC_ASIDE __attribute__((noinline, cold, unused)) static
#else
#define RC_ASIDE static inline
#endif
typedef void (*RcCode)(RcEnv *env, uint64_t pc);

struct RcEnv {
    unsigned char *state;
    const IrGuest *guest;
    uintptr_t delta;
    uint64_t limit;
    IrExit exit;
    RcCode (*resolve)(RcEnv *env, uint64_t target, uint64_t ret);
    uint32_t depth, budget;
    void *ctx;
    // Set where emitted code leaves without having kept the arithmetic flags right, because nobody
    // on the other side reads them there (values.h); 0 where the state is right whole.
    uint8_t flags_unspecified;
    // RC_LEVEL_CHECKED: what the analysis of the stack (stack.h) says of calls and returns, tested
    // each time one runs. Where the first one that did not hold was.
    uint64_t checks, checks_failed, check_failed_pc;
    // RC_LEVEL_FRAME: told of each store to the stack the code did not make, because it holds the
    // value in a variable and nobody else can see the cell (frame.h). NULL: nobody asks.
    void (*elided)(RcEnv *env, uint64_t addr, uint64_t value, unsigned bytes);
    uint64_t poison, poisoned; // RC_LEVEL_SIGNATURES: the value, and how many registers were given it
    // Calls a helper of the guest's front end for the code, where somebody wants to see each call
    // (a test of what the helper says it touches of the state). NULL: the code calls it itself.
    uint64_t (*helper)(RcEnv *env, const IrHelper *helper, uint64_t a, uint64_t b, uint64_t c);
};

static inline uint64_t rc_helper_call(RcEnv *env, uint32_t id, uint64_t a, uint64_t b, uint64_t c) {
    const IrHelper *helper = env->guest->helpers[id];
    return env->helper ? env->helper(env, helper, a, b, c) : helper->fn(env->state, a, b, c);
}

// RC_LEVEL_SIGNATURES: what a register is made to hold when the analysis says nobody will read it
// (stack.h: not what the callee takes, not what it gives) is RcEnv.poison, whatever the environment
// chooses. Nothing the code does that anybody sees may depend on it: run twice with two values, it
// differs only where nobody looks. RC_POISON is a value that is no address.
#define RC_POISON UINT64_C(0xdead5ca1ab1edead)
// The 8 bytes of the state at each of the n offsets are given it.
RC_ASIDE void rc_poison(RcEnv *env, const uint32_t *at, unsigned n) {
    env->poisoned += n;
    for (unsigned i = 0; i < n; ++i) memcpy(env->state + at[i], &env->poison, 8);
}

// One emitted function: where it is entered by a call, its code, and the addresses of its blocks
// (sorted): the code may be entered at any of them.
typedef struct RcEmitted {
    uint64_t entry;
    RcCode code;
    const uint64_t *blocks;
    uint32_t nblocks;
} RcEmitted;

// The little-endian value of 1, 2, 4 or 8 bytes at p, as ir_load_le and ir_store_le have it, in
// a form compilers make one load or store of.
static inline uint64_t rc_load(const unsigned char *p, unsigned bytes) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    uint64_t v = 0;
    switch (bytes) {
    case 1: return p[0];
    case 2: memcpy(&v, p, 2); return v;
    case 4: memcpy(&v, p, 4); return v;
    case 8: memcpy(&v, p, 8); return v;
    default: break;
    }
#endif
    return ir_load_le(p, bytes);
}

static inline void rc_store(unsigned char *p, uint64_t v, unsigned bytes) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    switch (bytes) {
    case 1: p[0] = (unsigned char)v; return;
    case 2: memcpy(p, &v, 2); return;
    case 4: memcpy(p, &v, 4); return;
    case 8: memcpy(p, &v, 8); return;
    default: break;
    }
#endif
    ir_store_le(p, v, bytes);
}

static inline IrV128 rc_load_v128(const unsigned char *p) { return (IrV128){rc_load(p, 8), rc_load(p + 8, 8)}; }

static inline void rc_store_v128(unsigned char *p, IrV128 v) {
    rc_store(p, v.lo, 8);
    rc_store(p + 8, v.hi, 8);
}

// The host bytes of `size` bytes of guest memory at `addr`, or NULL when they are not in the window.
static inline unsigned char *rc_mem(const RcEnv *env, uint64_t addr, uint64_t size) {
    if (addr >= env->limit || env->limit - addr < size) return NULL;
    return (unsigned char *)(uintptr_t)(addr + env->delta);
}


static inline void rc_elided(RcEnv *env, uint64_t addr, uint64_t value, unsigned bytes) {
    if (env->elided) env->elided(env, addr, value, bytes);
}

RC_ASIDE void rc_check_failed(RcEnv *env, uint64_t pc) {
    if (!env->checks_failed++) env->check_failed_pc = pc;
}
static inline void rc_check(RcEnv *env, int holds, uint64_t pc) {
    env->checks++;
    if (!holds) rc_check_failed(env, pc);
}
// What emitted code says of nearly every statement, short. Names it has there: `leave`, where the
// function is left from; `st`, the state; and, of the reading form's variables beside the
// registers (emit_c.c), `w` and `known`.
#define RC_FAULT(fault, write, stack, pc, addr)                        \
    do {                                                               \
        rc_leave_fault(env, fault, write, stack, UINT64_C(pc), addr);  \
        goto leave;                                                    \
    } while (0)
// The access whose host bytes are p (rc_mem) fails where there are none. _UNREAD: and nobody reads
// the flags then (RcEnv.flags_unspecified).
#define RC_MAPPED(p, write, stack, pc, addr)                           \
    do {                                                               \
        if (!p) RC_FAULT(IR_FAULT_MAPERR, write, stack, pc, addr);     \
    } while (0)
#define RC_MAPPED_UNREAD(p, write, stack, pc, addr)                    \
    do {                                                               \
        if (p) break;                                                  \
        env->flags_unspecified = 1;                                    \
        RC_FAULT(IR_FAULT_MAPERR, write, stack, pc, addr);             \
    } while (0)
#define RC_NAME(n, value) (w[n] = (uint64_t)(value), known[n] = 1)
#define RC_NAMED(n, value, pc)                                         \
    do {                                                               \
        if (known[n]) rc_check(env, w[n] == (uint64_t)(value), UINT64_C(pc)); \
    } while (0)
#define RC_KEPT(offset, value, pc) rc_check(env, rc_load(st + offset, 8) == value, UINT64_C(pc))

static inline void rc_leave(RcEnv *env, IrExitKind kind, uint64_t pc) {
    env->exit.kind = (uint8_t)kind;
    env->exit.pc = pc;
    memcpy(env->state + env->guest->pc_offset, &pc, sizeof pc);
}

RC_ASIDE void rc_leave_fault(RcEnv *env, int fault, int write, int stack, uint64_t pc, uint64_t addr) {
    env->exit.fault = (uint8_t)fault;
    env->exit.write = (uint8_t)write;
    env->exit.stack = (uint8_t)stack;
    env->exit.info = addr;
    rc_leave(env, IR_EXIT_FAULT, pc);
}

RC_ASIDE void rc_leave_trap(RcEnv *env, int trap, uint64_t pc, uint64_t info) {
    env->exit.trap = (uint8_t)trap;
    env->exit.info = info;
    rc_leave(env, IR_EXIT_TRAP, pc);
}

// ATOMIC_RMW and CMPXCHG of 1, 2, 4 or 8 bytes at p, which need not be aligned; the old value.
static inline uint64_t rc_atomic_rmw(unsigned char *p, IrRmw rmw, uint64_t v, unsigned bytes) {
#define RC_RMW(T)                                                                                   \
    do {                                                                                            \
        T *q = (T *)(void *)p, x = (T)v;                                                            \
        switch (rmw) {                                                                              \
        case IR_RMW_XCHG: return __atomic_exchange_n(q, x, __ATOMIC_SEQ_CST);                       \
        case IR_RMW_ADD: return __atomic_fetch_add(q, x, __ATOMIC_SEQ_CST);                         \
        case IR_RMW_AND: return __atomic_fetch_and(q, x, __ATOMIC_SEQ_CST);                         \
        case IR_RMW_OR: return __atomic_fetch_or(q, x, __ATOMIC_SEQ_CST);                           \
        default: return __atomic_fetch_xor(q, x, __ATOMIC_SEQ_CST);                                 \
        }                                                                                           \
    } while (0)
    typedef uint16_t __attribute__((aligned(1), may_alias)) rc_u16;
    typedef uint32_t __attribute__((aligned(1), may_alias)) rc_u32;
    typedef uint64_t __attribute__((aligned(1), may_alias)) rc_u64;
    switch (bytes) {
    case 1: RC_RMW(uint8_t);
    case 2: RC_RMW(rc_u16);
    case 4: RC_RMW(rc_u32);
    default: RC_RMW(rc_u64);
    }
#undef RC_RMW
}

static inline uint64_t rc_cmpxchg(unsigned char *p, uint64_t expected, uint64_t replacement, unsigned bytes) {
#define RC_CAS(T)                                                                                   \
    do {                                                                                            \
        T *q = (T *)(void *)p, e = (T)expected;                                                     \
        __atomic_compare_exchange_n(q, &e, (T)replacement, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);  \
        return e;                                                                                   \
    } while (0)
    typedef uint16_t __attribute__((aligned(1), may_alias)) rc_u16;
    typedef uint32_t __attribute__((aligned(1), may_alias)) rc_u32;
    typedef uint64_t __attribute__((aligned(1), may_alias)) rc_u64;
    switch (bytes) {
    case 1: RC_CAS(uint8_t);
    case 2: RC_CAS(rc_u16);
    case 4: RC_CAS(rc_u32);
    default: RC_CAS(rc_u64);
    }
#undef RC_CAS
}

// Running a function of the reading form by itself (emit_c.h, rc_emit_c_reading_run): called
// with what the state holds where it takes its parameters, its result written to `result`
// (`bytes` of it are the function's to give; none when it has no result). `alone`: it can be: the
// program's model has it leave only by returning, with no jump to another function, no system
// call and no call but direct ones of functions that can be called so (1: it calls none; 2: some).
typedef struct RcReadingRun RcReadingRun;
struct RcReadingRun {
    uint64_t entry;
    void (*run)(const unsigned char *state, unsigned char *result);
    uint32_t result; // the state's offset of the register the result comes in, or UINT32_MAX
    uint32_t bytes;
    uint32_t alone;
    uint32_t passing; // bit i: it takes the i-th register arguments are passed in (rc_reading_passing[])
    uint32_t vectors; // bit i: the i-th vector register they are passed in (RcReadingProgram.vectors)
    uint32_t others;  // it takes something else: another register, or words of the stack
    uint64_t stack;   // bit n: it takes the n-th word of the stack above where it returns to. The word is then the
                      // function's own: what it leaves there is nothing its caller may read
};
// All of a program's (`rc_reading_program`), and the places in a state of: the registers arguments
// are passed in, in their order, and the vector registers, with the names the text gives them; and
// those no function of the program writes.
typedef struct RcReadingProgram {
    const RcReadingRun *run;
    size_t nrun;
    const uint32_t *passing;
    size_t npassing;
    const uint32_t *vectors;
    const char *const *vector_names;
    size_t nvectors;
    const uint32_t *unwritten;
    size_t nunwritten;
} RcReadingProgram;

#endif
