// rsb.c: does the host's return-stack predictor survive the shapes a translator would give it?
//
// The x86-64 shadow engine translates a guest `ret` into a lookup and an indirect `jmp`, so a
// return whose target varies (one function called from many sites) is predicted by the indirect
// branch predictor, not by the return-stack buffer (RSB). runtime/refactor/perf-shadow.md
// steps 2 and 16 tried to give guest returns to the host's `call`/`ret` (designs A and B) and
// measured them slower on a KVM virtual machine without a PMU; this program measures only the
// branch shapes, with no translator, so that the question can be settled on other machines.
//
// Each case calls one leaf function 8 times per loop iteration, from one call site (mono) or
// from 8 call sites in turn (poly), or 8 times a step from one of 8 call sites picked at random
// through a jump table (rand: the return's target follows data, as an interpreter's does; the
// pick's own misprediction is the same in every shape, so compare rand cases with each other),
// and reports nanoseconds per call and return:
//
//   native  host `call` and `ret`: what the RSB gives
//   jmp     today's shape: the caller pushes the guest return address and jumps; the leaf pops
//           it, looks its continuation up in a table and leaves with one shared `jmp *` (BTB)
//   b       design B: a host `call` to a stub that overwrites the pushed host address with the
//           guest return address; the leaf looks the continuation up, writes it back over the
//           guest address and leaves with a host `ret`
//   a       design A: the guest return address goes on the guest stack, the host `call` and
//           `ret` run on a separate host stack (switch with `xchg rsp`)
//
// If `b` or `a` costs about what `native` costs in the poly case, the RSB survives the shape
// and design B or A is worth building again; if they cost what `jmp` costs or more, they are
// not. Read the mispredictions directly where a PMU is exposed:
//
//   cc -O2 -o rsb tests/perf/rsb.c
//   ./rsb                                  # all cases, best of 5 runs each
//   perf stat -e branches,branch-misses ./rsb b-poly
//
// x86-64 only.

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if !defined(__x86_64__)
int main(void) {
    fputs("rsb: x86-64 only\n", stderr);
    return 2;
}
#else

uint64_t rsb_native_mono(uint64_t rounds);
uint64_t rsb_native_poly(uint64_t rounds);
uint64_t rsb_jmp_mono(uint64_t rounds);
uint64_t rsb_jmp_poly(uint64_t rounds);
uint64_t rsb_b_mono(uint64_t rounds);
uint64_t rsb_b_poly(uint64_t rounds);
uint64_t rsb_a_mono(uint64_t rounds);
uint64_t rsb_a_poly(uint64_t rounds);
uint64_t rsb_native_rand(uint64_t rounds);
uint64_t rsb_jmp_rand(uint64_t rounds);
uint64_t rsb_b_rand(uint64_t rounds);
uint64_t rsb_a_rand(uint64_t rounds);

// Every function saves the registers it uses beyond rax, rcx, rdx, rdi, r11 (r12 is the loop
// counter, r13 the table, r15 the host stack of design A). The leaf computes
// rax = 3 * rdi + 1, and every call passes the previous result, so the calls form one chain.
__asm__(
    ".text\n"
    ".macro rsb_enter\n"
    "    push %r12\n    push %r13\n    push %r15\n"
    "    mov %rdi, %r12\n    xor %eax, %eax\n"
    ".endm\n"
    ".macro rsb_leave\n"
    "    pop %r15\n    pop %r13\n    pop %r12\n    ret\n"
    ".endm\n"

    // native
    "rsb_leaf_native:\n"
    "    lea 1(%rdi,%rdi,2), %rax\n    ret\n"
    ".globl rsb_native_mono\nrsb_native_mono:\n"
    "    rsb_enter\n    shl $3, %r12\n"
    "1:  mov %rax, %rdi\n    call rsb_leaf_native\n    dec %r12\n    jnz 1b\n"
    "    rsb_leave\n"
    ".globl rsb_native_poly\nrsb_native_poly:\n"
    "    rsb_enter\n"
    "1:\n"
    "    .irp k,0,1,2,3,4,5,6,7\n"
    "    mov %rax, %rdi\n    call rsb_leaf_native\n"
    "    .endr\n"
    "    dec %r12\n    jnz 1b\n"
    "    rsb_leave\n"

    // jmp: push the guest return address (here an index), jump; pop, look up, jmp *
    "rsb_leaf_jmp:\n"
    "    lea 1(%rdi,%rdi,2), %rax\n"
    "    pop %rcx\n    jmp *(%r13,%rcx,8)\n"
    ".globl rsb_jmp_mono\nrsb_jmp_mono:\n"
    "    rsb_enter\n    shl $3, %r12\n    lea rsb_jmp_mono_table(%rip), %r13\n"
    "1:  mov %rax, %rdi\n    push $0\n    jmp rsb_leaf_jmp\n"
    "rsb_jmp_mono_c0:\n"
    "    dec %r12\n    jnz 1b\n"
    "    rsb_leave\n"
    ".globl rsb_jmp_poly\nrsb_jmp_poly:\n"
    "    rsb_enter\n    lea rsb_jmp_poly_table(%rip), %r13\n"
    "1:\n"
    "    .irp k,0,1,2,3,4,5,6,7\n"
    "    mov %rax, %rdi\n    push $\\k\n    jmp rsb_leaf_jmp\n"
    "rsb_jmp_poly_c\\k:\n"
    "    .endr\n"
    "    dec %r12\n    jnz 1b\n"
    "    rsb_leave\n"

    // design B: host call to a stub that puts the guest address in the slot; the leaf puts the
    // host continuation back and returns with a host ret
    "rsb_leaf_b:\n"
    "    lea 1(%rdi,%rdi,2), %rax\n"
    "    mov (%rsp), %rcx\n    mov (%r13,%rcx,8), %rdx\n    mov %rdx, (%rsp)\n    ret\n"
    ".globl rsb_b_mono\nrsb_b_mono:\n"
    "    rsb_enter\n    shl $3, %r12\n    lea rsb_b_mono_table(%rip), %r13\n"
    "1:  mov %rax, %rdi\n    call rsb_b_mono_s0\n"
    "rsb_b_mono_c0:\n"
    "    dec %r12\n    jnz 1b\n"
    "    rsb_leave\n"
    "rsb_b_mono_s0:\n    movq $0, (%rsp)\n    jmp rsb_leaf_b\n"
    ".globl rsb_b_poly\nrsb_b_poly:\n"
    "    rsb_enter\n    lea rsb_b_poly_table(%rip), %r13\n"
    "1:\n"
    "    .irp k,0,1,2,3,4,5,6,7\n"
    "    mov %rax, %rdi\n    call rsb_b_poly_s\\k\n"
    "rsb_b_poly_c\\k:\n"
    "    .endr\n"
    "    dec %r12\n    jnz 1b\n"
    "    rsb_leave\n"
    "    .irp k,0,1,2,3,4,5,6,7\n"
    "rsb_b_poly_s\\k:\n    movq $\\k, (%rsp)\n    jmp rsb_leaf_b\n"
    "    .endr\n"

    // design A: guest return address on the guest stack, host call and ret on the host stack
    // in r15
    "rsb_leaf_a:\n"
    "    lea 1(%rdi,%rdi,2), %rax\n"
    "    add $8, %rsp\n    xchg %rsp, %r15\n    ret\n"
    ".globl rsb_a_mono\nrsb_a_mono:\n"
    "    rsb_enter\n    shl $3, %r12\n    lea rsb_a_stack_end(%rip), %r15\n"
    "1:  mov %rax, %rdi\n    push $0\n    xchg %rsp, %r15\n    call rsb_a_mono_s0\n"
    "    xchg %rsp, %r15\n"
    "    dec %r12\n    jnz 1b\n"
    "    rsb_leave\n"
    "rsb_a_mono_s0:\n    xchg %rsp, %r15\n    jmp rsb_leaf_a\n"
    ".globl rsb_a_poly\nrsb_a_poly:\n"
    "    rsb_enter\n    lea rsb_a_stack_end(%rip), %r15\n"
    "1:\n"
    "    .irp k,0,1,2,3,4,5,6,7\n"
    "    mov %rax, %rdi\n    push $\\k\n    xchg %rsp, %r15\n    call rsb_a_poly_s\\k\n"
    "    xchg %rsp, %r15\n"
    "    .endr\n"
    "    dec %r12\n    jnz 1b\n"
    "    rsb_leave\n"
    "    .irp k,0,1,2,3,4,5,6,7\n"
    "rsb_a_poly_s\\k:\n    xchg %rsp, %r15\n    jmp rsb_leaf_a\n"
    "    .endr\n"


    // rand: each step a xorshift generator in r14 picks one of 8 call sites through a jump table (the same
    // selection, and its mispredictions, in every shape), so the return's target follows data
    // and no history predicts it: only a return-stack predictor gets it right
    ".macro rsb_rand_enter table\n"
    "    rsb_enter\n    push %r14\n    push %rbx\n    shl $3, %r12\n"
    "    mov $0x9e3779b97f4a7c15, %r14\n    lea \\table(%rip), %rbx\n"
    ".endm\n"
    ".macro rsb_rand_pick\n"
    "    mov %r14, %rcx\n    shl $13, %rcx\n    xor %rcx, %r14\n"
    "    mov %r14, %rcx\n    shr $7, %rcx\n    xor %rcx, %r14\n"
    "    mov %r14, %rcx\n    shl $17, %rcx\n    xor %rcx, %r14\n"
    "    mov %r14, %rcx\n    shr $61, %rcx\n    jmp *(%rbx,%rcx,8)\n"
    ".endm\n"
    ".macro rsb_rand_leave\n"
    "    pop %rbx\n    pop %r14\n    rsb_leave\n"
    ".endm\n"
    ".globl rsb_native_rand\nrsb_native_rand:\n"
    "    rsb_rand_enter rsb_native_rand_sites\n"
    "rsb_native_rand_next:\n    dec %r12\n    js 9f\n    rsb_rand_pick\n"
    "    .irp k,0,1,2,3,4,5,6,7\n"
    "rsb_native_rand_site\\k:\n    mov %rax, %rdi\n    call rsb_leaf_native\n    jmp rsb_native_rand_next\n"
    "    .endr\n"
    "9:  rsb_rand_leave\n"
    ".globl rsb_jmp_rand\nrsb_jmp_rand:\n"
    "    rsb_rand_enter rsb_jmp_rand_sites\n    lea rsb_jmp_rand_table(%rip), %r13\n"
    "rsb_jmp_rand_next:\n    dec %r12\n    js 9f\n    rsb_rand_pick\n"
    "    .irp k,0,1,2,3,4,5,6,7\n"
    "rsb_jmp_rand_site\\k:\n    mov %rax, %rdi\n    push $\\k\n    jmp rsb_leaf_jmp\n"
    "rsb_jmp_rand_c\\k:\n    jmp rsb_jmp_rand_next\n"
    "    .endr\n"
    "9:  rsb_rand_leave\n"
    ".globl rsb_b_rand\nrsb_b_rand:\n"
    "    rsb_rand_enter rsb_b_rand_sites\n    lea rsb_b_rand_table(%rip), %r13\n"
    "rsb_b_rand_next:\n    dec %r12\n    js 9f\n    rsb_rand_pick\n"
    "    .irp k,0,1,2,3,4,5,6,7\n"
    "rsb_b_rand_site\\k:\n    mov %rax, %rdi\n    call rsb_b_rand_s\\k\n"
    "rsb_b_rand_c\\k:\n    jmp rsb_b_rand_next\n"
    "    .endr\n"
    "9:  rsb_rand_leave\n"
    "    .irp k,0,1,2,3,4,5,6,7\n"
    "rsb_b_rand_s\\k:\n    movq $\\k, (%rsp)\n    jmp rsb_leaf_b\n"
    "    .endr\n"
    ".globl rsb_a_rand\nrsb_a_rand:\n"
    "    rsb_rand_enter rsb_a_rand_sites\n    lea rsb_a_stack_end(%rip), %r15\n"
    "rsb_a_rand_next:\n    dec %r12\n    js 9f\n    rsb_rand_pick\n"
    "    .irp k,0,1,2,3,4,5,6,7\n"
    "rsb_a_rand_site\\k:\n    mov %rax, %rdi\n    push $\\k\n    xchg %rsp, %r15\n    call rsb_a_rand_s\\k\n"
    "    xchg %rsp, %r15\n    jmp rsb_a_rand_next\n"
    "    .endr\n"
    "9:  rsb_rand_leave\n"
    "    .irp k,0,1,2,3,4,5,6,7\n"
    "rsb_a_rand_s\\k:\n    xchg %rsp, %r15\n    jmp rsb_leaf_a\n"
    "    .endr\n"

    ".data\n.balign 8\n"
    "rsb_jmp_mono_table:\n    .quad rsb_jmp_mono_c0\n"
    "rsb_jmp_poly_table:\n"
    "    .irp k,0,1,2,3,4,5,6,7\n    .quad rsb_jmp_poly_c\\k\n    .endr\n"
    "rsb_b_mono_table:\n    .quad rsb_b_mono_c0\n"
    "rsb_b_poly_table:\n"
    "    .irp k,0,1,2,3,4,5,6,7\n    .quad rsb_b_poly_c\\k\n    .endr\n"
    "rsb_jmp_rand_table:\n"
    "    .irp k,0,1,2,3,4,5,6,7\n    .quad rsb_jmp_rand_c\\k\n    .endr\n"
    "rsb_b_rand_table:\n"
    "    .irp k,0,1,2,3,4,5,6,7\n    .quad rsb_b_rand_c\\k\n    .endr\n"
    "rsb_native_rand_sites:\n"
    "    .irp k,0,1,2,3,4,5,6,7\n    .quad rsb_native_rand_site\\k\n    .endr\n"
    "rsb_jmp_rand_sites:\n"
    "    .irp k,0,1,2,3,4,5,6,7\n    .quad rsb_jmp_rand_site\\k\n    .endr\n"
    "rsb_b_rand_sites:\n"
    "    .irp k,0,1,2,3,4,5,6,7\n    .quad rsb_b_rand_site\\k\n    .endr\n"
    "rsb_a_rand_sites:\n"
    "    .irp k,0,1,2,3,4,5,6,7\n    .quad rsb_a_rand_site\\k\n    .endr\n"
    ".bss\n.balign 16\n"
    "    .skip 4096\nrsb_a_stack_end:\n"
    ".text\n");

static const struct {
    const char *name;
    uint64_t (*run)(uint64_t);
} cases[] = {
    {"native-mono", rsb_native_mono}, {"native-poly", rsb_native_poly},
    {"jmp-mono", rsb_jmp_mono},       {"jmp-poly", rsb_jmp_poly},
    {"b-mono", rsb_b_mono},           {"b-poly", rsb_b_poly},
    {"a-mono", rsb_a_mono},           {"a-poly", rsb_a_poly},
    {"native-rand", rsb_native_rand}, {"jmp-rand", rsb_jmp_rand},
    {"b-rand", rsb_b_rand},           {"a-rand", rsb_a_rand},
};

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e9 + ts.tv_nsec;
}

int main(int argc, char **argv) {
    const uint64_t rounds = 5000000; // 40 million calls per run
    const char *only = argc > 1 ? argv[1] : NULL;
    uint64_t expect = 0;
    int ran = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        if (only && strcmp(only, cases[i].name)) continue;
        double best = 0;
        uint64_t result = 0;
        for (int run = 0; run < (only ? 1 : 5); ++run) {
            double start = now_ns();
            result = cases[i].run(rounds);
            double ns = (now_ns() - start) / (rounds * 8.0);
            if (!run || ns < best) best = ns;
        }
        if (!ran) expect = result;
        if (result != expect) {
            fprintf(stderr, "rsb: %s computed %016llx, expected %016llx\n", cases[i].name,
                    (unsigned long long)result, (unsigned long long)expect);
            return 1;
        }
        printf("%-12s %6.2f ns per call and return\n", cases[i].name, best);
        ++ran;
    }
    if (!ran) {
        fprintf(stderr, "rsb: no case named %s\n", only);
        return 2;
    }
    return 0;
}
#endif
