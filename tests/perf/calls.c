// Guest benchmark for tests/perf/bench.py (cpu.*): call-heavy code, where a translator pays for
// every return and indirect branch. Each workload prints its name, a checksum (the same under every
// engine) and the milliseconds it took.
//
//   calls [WORKLOAD [SCALE]]   WORKLOAD is one of those below, or all (the default: the first
//                              four); SCALE multiplies the work (default 1)
//
//   fib       recursive Fibonacci: one call and one return per node, two call sites per return
//   dispatch  calls through a table of function pointers, as virtual calls are made
//   interp    a bytecode interpreter: a switch (an indirect jump through a table) per instruction
//             and a call per arithmetic operation
//   unwind    setjmp/longjmp out of nested calls: returns that never happen, which a return
//             predictor must survive
//
// Mechanism benchmarks, each isolating one kind of branch a translator handles (the difference
// between two of them that differ in one respect measures that respect):
//
//   ret-mono    a leaf called from one call site: its return always goes to the same place
//   ret-poly    the same leaf called from eight call sites in turn: its return goes to each
//   ind-fixed   an indirect call whose target never changes
//   ind-rotate  an indirect call through a table in a fixed rotation of eight targets
//   jcc         a loop of predictable conditional branches and no calls

#define _GNU_SOURCE
// CALLS_NO_UNWIND leaves `unwind` out, for a C library without setjmp (plain WASI: five.c).
#ifndef CALLS_NO_UNWIND
#include <setjmp.h>
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

__attribute__((noinline)) static uint64_t fib(unsigned n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }

typedef uint64_t (*Op)(uint64_t, uint64_t);
__attribute__((noinline)) static uint64_t op_add(uint64_t a, uint64_t b) { return a + b; }
__attribute__((noinline)) static uint64_t op_xor(uint64_t a, uint64_t b) { return a ^ (b * 3); }
__attribute__((noinline)) static uint64_t op_mul(uint64_t a, uint64_t b) { return a * (b | 1); }
__attribute__((noinline)) static uint64_t op_rot(uint64_t a, uint64_t b) { return a << (b & 7) | a >> (64 - (b & 7) - 1); }
__attribute__((noinline)) static uint64_t op_sub(uint64_t a, uint64_t b) { return a - (b >> 1); }

static Op volatile ops[8] = {op_add, op_xor, op_mul, op_rot, op_sub, op_add, op_mul, op_xor};

static uint64_t dispatch(uint64_t rounds) {
    uint64_t acc = 1, x = 0x9e3779b97f4a7c15u;
    for (uint64_t i = 0; i < rounds; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        acc = ops[x & 7](acc, i);
    }
    return acc;
}

enum { OP_PUSH, OP_ADD, OP_MUL, OP_DUP, OP_SWAP, OP_DROP, OP_JNZ, OP_DEC, OP_HALT };

__attribute__((noinline)) static uint64_t vm_add(uint64_t a, uint64_t b) { return a + b; }
__attribute__((noinline)) static uint64_t vm_mul(uint64_t a, uint64_t b) { return a * b + 1; }

static uint64_t interp(uint64_t rounds) {
    // acc = 0; n = rounds; do { acc = acc * 3 + n; } while (--n);
    static const int64_t code[] = {
        OP_PUSH, 0,                 // acc
        OP_PUSH, 0,                 // n (patched below)
        /* 4 */ OP_SWAP, OP_PUSH, 3, OP_MUL, OP_SWAP, OP_DUP, OP_SWAP, OP_DROP, // acc*3+1, n
        OP_DUP, OP_SWAP, OP_DROP, OP_SWAP, OP_DUP, OP_DROP, OP_SWAP, // shuffle
        OP_DEC, OP_DUP, OP_JNZ, 4,
        OP_DROP, OP_HALT,
    };
    int64_t program[sizeof(code) / sizeof(code[0])];
    memcpy(program, code, sizeof(code));
    program[3] = (int64_t)rounds;
    uint64_t stack[64];
    size_t sp = 0, pc = 0;
    for (;;) {
        switch (program[pc++]) {
        case OP_PUSH: stack[sp++] = (uint64_t)program[pc++]; break;
        case OP_ADD: --sp; stack[sp - 1] = vm_add(stack[sp - 1], stack[sp]); break;
        case OP_MUL: --sp; stack[sp - 1] = vm_mul(stack[sp - 1], stack[sp]); break;
        case OP_DUP: stack[sp] = stack[sp - 1]; ++sp; break;
        case OP_SWAP: { uint64_t t = stack[sp - 1]; stack[sp - 1] = stack[sp - 2]; stack[sp - 2] = t; break; }
        case OP_DROP: --sp; break;
        case OP_JNZ: { int64_t target = program[pc++]; if (stack[--sp]) pc = (size_t)target; break; }
        case OP_DEC: stack[sp - 1] = vm_add(stack[sp - 1], (uint64_t)-1); break;
        case OP_HALT: return stack[sp - 1];
        default: abort();
        }
    }
}

#ifndef CALLS_NO_UNWIND
static jmp_buf unwind_target;

__attribute__((noinline)) static uint64_t descend(unsigned depth, uint64_t value) {
    if (!depth) longjmp(unwind_target, (int)(value & 0x7f) + 1);
    return descend(depth - 1, value * 31 + depth) + 1;
}

static uint64_t unwind(uint64_t rounds) {
    uint64_t acc = 0;
    for (volatile uint64_t i = 0; i < rounds; i = i + 1) {
        int got = setjmp(unwind_target);
        if (got) {
            acc += (uint64_t)got;
            continue;
        }
        // Calls that return normally, then a descent that is unwound.
        acc += fib(8);
        descend((unsigned)(i % 24) + 1, i);
    }
    return acc;
}
#endif

// The leaf of ret-mono and ret-poly: never inlined, never a tail call.
__attribute__((noinline)) static uint64_t leaf(uint64_t a) {
    __asm__ volatile("" : "+r"(a));
    return a * 3 + 1;
}

static uint64_t ret_mono(uint64_t rounds) {
    uint64_t acc = 0;
    for (uint64_t i = 0; i < rounds; ++i) acc = leaf(acc ^ i);
    return acc;
}

static uint64_t ret_poly(uint64_t rounds) {
    uint64_t acc = 0;
    for (uint64_t i = 0; i < rounds; i += 8) {
        acc = leaf(acc ^ i);
        acc = leaf(acc + 1);
        acc = leaf(acc ^ 2);
        acc = leaf(acc + 3);
        acc = leaf(acc ^ 4);
        acc = leaf(acc + 5);
        acc = leaf(acc ^ 6);
        acc = leaf(acc + 7);
    }
    return acc;
}

static Op volatile fixed_op = op_xor;

static uint64_t ind_fixed(uint64_t rounds) {
    uint64_t acc = 1;
    for (uint64_t i = 0; i < rounds; ++i) acc = fixed_op(acc, i);
    return acc;
}

static uint64_t ind_rotate(uint64_t rounds) {
    uint64_t acc = 1;
    for (uint64_t i = 0; i < rounds; ++i) acc = ops[i & 7](acc, i);
    return acc;
}

// Each arm holds an asm of its own that the compiler must not run unless the arm is taken, so it
// keeps a branch rather than a conditional move.
#define ARM(tag, x) __asm__ volatile("# " tag : "+r"(x))
static uint64_t jcc(uint64_t rounds) {
    uint64_t a = 1, b = 2;
    for (uint64_t i = 0; i < rounds; ++i) {
        if (i & 1) { ARM("1", a); a += i; } else { ARM("2", b); b ^= i; }
        if (i & 2) { ARM("3", a); a ^= b; }
        if ((i & 12) == 4) { ARM("4", b); b += 3; }
        if (a > b) { ARM("5", a); a -= b >> 1; } else { ARM("6", b); b -= a >> 2; }
    }
    return a ^ b;
}

static int run(const char *name, unsigned scale) {
    uint64_t result;
    double start = now_ms();
    if (!strcmp(name, "fib")) {
        result = 0;
        for (unsigned i = 0; i < scale; ++i) result += fib(35);
    }
    else if (!strcmp(name, "dispatch")) result = dispatch(20000000ull * scale);
    else if (!strcmp(name, "interp")) result = interp(4000000ull * scale);
#ifndef CALLS_NO_UNWIND
    else if (!strcmp(name, "unwind")) result = unwind(1000000ull * scale);
#endif
    else if (!strcmp(name, "ret-mono")) result = ret_mono(50000000ull * scale);
    else if (!strcmp(name, "ret-poly")) result = ret_poly(50000000ull * scale);
    else if (!strcmp(name, "ind-fixed")) result = ind_fixed(50000000ull * scale);
    else if (!strcmp(name, "ind-rotate")) result = ind_rotate(50000000ull * scale);
    else if (!strcmp(name, "jcc")) result = jcc(100000000ull * scale);
    else return -1;
    printf("%-8s %016llx %8.1f ms\n", name, (unsigned long long)result, now_ms() - start);
    return 0;
}

int main(int argc, char **argv) {
    const char *which = argc > 1 ? argv[1] : "all";
    unsigned scale = argc > 2 ? (unsigned)strtoul(argv[2], NULL, 10) : 1;
    if (!scale) scale = 1;
    if (strcmp(which, "all")) return run(which, scale) ? 2 : 0;
    static const char *const all[] = {"fib", "dispatch", "interp", "unwind"};
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); ++i) run(all[i], scale);
    return 0;
}
