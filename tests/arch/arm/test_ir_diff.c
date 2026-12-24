// The AArch32 front end of the IR against an ARM CPU: random A32 and T32 instructions of every class
// user mode has, each run once on the CPU and once through aarch32_lift_block, ir_check and the
// interpreter, from the same registers, flags, VFP state and memory (refactor/58-aarch32.md). It is an ARM program itself, so the CPU is that of qemu-arm where there is no other
// (tests/arch/arm/run.sh).
//
//   test_ir_diff [COUNT [SEED [CLASS]]]
//
// An instruction that the CPU refuses and the front end takes, or the other way round, counts as a
// difference unless the class says that its encodings have UNPREDICTABLE holes.

#include "abi/aarch64/context.h"
#include "arch/aarch32/lift.h"
#include "arch/aarch64/cpu_state.h"
#include "arch/ir/ir_interp.h"

#include <inttypes.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum { MEM = 1024, CODE = 0x800, DATA = 0x1000 };

typedef struct {
    uint32_t r[15], cpsr, fpscr, sp;
    _Alignas(8) uint64_t d[32];
} Native;

static unsigned char *page; // code at CODE, the native state at DATA
static _Alignas(16) unsigned char memory[MEM], before[MEM], after[MEM];
static sigjmp_buf escape;
static volatile int caught;
static void on_signal(int signal) {
    caught = signal;
    siglongjmp(escape, 1);
}

static uint64_t rng;
static uint32_t rnd(void) {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return (uint32_t)(rng * UINT64_C(0x2545f4914f6cdd1d) >> 32);
}
static uint32_t value(void) {
    static const uint32_t edges[] = {0, 1, 2, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff, 31, 32, 33, 0x7fff7fff, 0x80008000};
    return rnd() % 3 ? rnd() : edges[rnd() % (sizeof edges / sizeof *edges)];
}
static uint32_t single(void) {
    static const uint32_t edges[] = {0, 0x80000000, 0x3f800000, 0xbf800000, 0x3f000000, 0x40200000, 0x7f800000, 0xff800000,
                                     0x7fc00000, 0x7f7fffff, 0x00800000, 0x00000001, 0x4f000000, 0xcf000000, 0x4f800000, 0x3effffff};
    unsigned how = rnd() % 4;
    if (how == 0) return edges[rnd() % (sizeof edges / sizeof *edges)];
    if (how == 1) return value();
    return (rnd() & 0x807fffff) | (100 + rnd() % 56) << 23;
}
static uint64_t vector_value(void) {
    double x;
    uint64_t v;
    switch (rnd() % 4) {
    case 0: x = (double)(int32_t)value() / (1 << rnd() % 8); memcpy(&v, &x, 8); return v;
    case 1: return (uint64_t)value() << 32 | value();
    default: return (uint64_t)single() << 32 | single();
    }
}

// What the interpreter sees: memory[] at its own address, and the code.
static uint32_t touched_outside;
static int guest_read(void *ctx, uint64_t addr, void *out, size_t size) {
    (void)ctx;
    uint64_t at = addr - (uintptr_t)memory;
    if (at >= MEM || size > MEM - at) return touched_outside = 1, IR_FAULT_MAPERR;
    memcpy(out, memory + at, size);
    return 0;
}
static int guest_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    (void)ctx;
    uint64_t at = addr - (uintptr_t)memory;
    if (at >= MEM || size > MEM - at) return touched_outside = 1, IR_FAULT_MAPERR;
    memcpy(memory + at, in, size);
    return 0;
}
static uint32_t code_at;
static unsigned code_len;
static unsigned char code[16];
static size_t fetch(void *ctx, uint64_t at, unsigned char *out, size_t max) {
    (void)ctx;
    uint64_t off = at - code_at;
    if (off >= code_len) return 0;
    if (max > code_len - off) max = code_len - (size_t)off;
    memcpy(out, code + off, max);
    return max;
}

// The front end's CPU, which is AArch64's in AArch32 state, from the program's registers and back.
static void enter(AArch64CpuState *s, const Native *from, int thumb) {
    enum { CPSR_USER = 0x10, CPSR_T = 0x20 };
    aarch64_cpu_state_init(s, NULL);
    GuestContext regs = {.pc = code_at, .pstate = from->cpsr | CPSR_USER | (thumb ? CPSR_T : 0),
                         .fpcr = from->fpscr & 0x07ffff00u, .fpsr = from->fpscr & 0xf80000ffu};
    for (unsigned r = 0; r < 15; ++r) regs.x[r] = from->r[r];
    aarch64_cpu_state_load(s, &regs);
    memcpy(s->vreg, from->d, sizeof from->d); // Qn is Vn
}
static void leave(const AArch64CpuState *s, Native *to) {
    GuestContext regs = {0};
    aarch64_cpu_state_save(s, &regs);
    memset(to, 0, sizeof *to);
    for (unsigned r = 0; r < 15; ++r) to->r[r] = (uint32_t)regs.x[r];
    to->cpsr = (uint32_t)regs.pstate;
    to->fpscr = regs.fpcr | regs.fpsr;
    memcpy(to->d, s->vreg, sizeof to->d);
}

// Builds the native run of `code` and says where the code lies.
static uint32_t *put(uint32_t *p, uint32_t word) {
    *p = word;
    return p + 1;
}
static uint32_t *pc_relative(uint32_t *p, uint32_t op, unsigned rt, size_t field) {
    uint32_t from = (uint32_t)(uintptr_t)p + 8, to = (uint32_t)(uintptr_t)page + DATA + (uint32_t)field;
    return put(p, op | rt << 12 | (to - from));
}
enum { LDR = 0xe59f0000, STR = 0xe58f0000 };
static void build(int thumb) {
    uint32_t *p = (uint32_t *)(page + CODE), base = (uint32_t)(uintptr_t)page + DATA + offsetof(Native, d);
    p = put(p, 0xe92d5ff0);                               // push {r4-r12, lr}
    p = put(p, 0xed2d8b10);                               // vpush {d8-d15}
    p = pc_relative(p, STR, 13, offsetof(Native, sp));
    p = put(p, 0xe3000000 | (base & 0xfff) | (base >> 12 & 15) << 16); // movw, movt r0
    p = put(p, 0xe3400000 | (base >> 16 & 0xfff) | base >> 28 << 16);
    p = put(p, 0xecb00b20);                               // vldmia r0!, {d0-d15}
    p = put(p, 0xecf00b20);                               // vldmia r0!, {d16-d31}
    p = pc_relative(p, LDR, 0, offsetof(Native, fpscr));
    p = put(p, 0xeee10a10);                               // vmsr fpscr, r0
    p = pc_relative(p, LDR, 0, offsetof(Native, cpsr));
    p = put(p, 0xe12cf000);                               // msr apsr_nzcvqg, r0
    for (unsigned r = 0; r < 15; ++r) p = pc_relative(p, LDR, r, offsetof(Native, r) + 4 * r);
    if (thumb) {
        p = put(p, 0xe51ff004);                           // ldr pc, [pc, #-4]
        p[0] = (uint32_t)(uintptr_t)(p + 1) | 1, ++p;
    }
    code_at = (uint32_t)(uintptr_t)p;
    memcpy(p, code, code_len);
    unsigned char *end = (unsigned char *)p + code_len;
    if (thumb) {
        if ((uintptr_t)end & 2) memcpy(end, "\x00\xbf", 2), end += 2; // nop
        memcpy(end, "\x78\x47\x00\xbf", 4), end += 4;                  // bx pc; nop
    }
    p = (uint32_t *)(void *)end;
    for (unsigned r = 0; r < 15; ++r) p = pc_relative(p, STR, r, offsetof(Native, r) + 4 * r);
    p = put(p, 0xe10f0000);                               // mrs r0, cpsr
    p = pc_relative(p, STR, 0, offsetof(Native, cpsr));
    p = put(p, 0xeef10a10);                               // vmrs r0, fpscr
    p = pc_relative(p, STR, 0, offsetof(Native, fpscr));
    p = put(p, 0xe3000000 | (base & 0xfff) | (base >> 12 & 15) << 16);
    p = put(p, 0xe3400000 | (base >> 16 & 0xfff) | base >> 28 << 16);
    p = put(p, 0xeca00b20);
    p = put(p, 0xece00b20);
    p = pc_relative(p, LDR, 13, offsetof(Native, sp));
    p = put(p, 0xecbd8b10);                               // vpop {d8-d15}
    p = put(p, 0xe8bd9ff0);                               // pop {r4-r12, pc}
    __builtin___clear_cache((char *)page + CODE, (char *)p);
}

static int run_native(void) {
    caught = 0;
    alarm(5); // an instruction that branched away is a difference, not the end of the test
    if (!sigsetjmp(escape, 1)) {
        void (*run)(void) = (void (*)(void))(uintptr_t)(page + CODE);
        run();
    }
    alarm(0);
    __asm__ volatile("vmsr fpscr, %0" : : "r"(0)); // the interpreter rounds to nearest
    return caught;
}

// ---- The classes ----------------------------------------------------------------------------------

enum {
    T16 = 1, T32 = 2, IT = 4,
    NO15 = 8,     // reject encodings with a register field of 15 (A32: every nibble that may be one)
    HOLES = 16,   // UNPREDICTABLE encodings: a refusal of one side alone is not a difference
    NAN_ANY = 32, // which NaN a result is differs: section 5
    COND = 64,    // A32: a random condition
};
typedef struct { const char *name; uint32_t fixed, mask; unsigned flags; } Class;
static const Class classes[] = {
    {"a32 dp register", 0x00000000, 0x0e000010, COND | NO15 | HOLES},
    {"a32 dp shifted by register", 0x00000010, 0x0e000090, COND | NO15 | HOLES},
    {"a32 dp immediate", 0x02000000, 0x0e000000, COND | NO15 | HOLES},
    {"a32 multiply", 0x00000090, 0x0f0000f0, COND | NO15 | HOLES},
    {"a32 halfword multiply", 0x01000080, 0x0f900090, COND | NO15 | HOLES},
    {"a32 saturating add", 0x01000050, 0x0f900ff0, COND | NO15 | HOLES},
    {"a32 crc32", 0xe1000040, 0xff900df0, NO15 | HOLES},
    {"a32 clz", 0x016f0f10, 0x0fff0ff0, COND | NO15},
    {"a32 load/store", 0x04000000, 0x0e000000, COND | NO15 | HOLES},
    {"a32 load/store register", 0x06000000, 0x0e000010, COND | NO15 | HOLES},
    {"a32 extra load/store", 0x000000b0, 0x0e0000f0, COND | NO15 | HOLES},
    {"a32 extra signed", 0x000000d0, 0x0e0000d0, COND | NO15 | HOLES},
    {"a32 exclusive", 0x01800f90, 0x0f800ff0, COND | NO15 | HOLES},
    {"a32 acquire release", 0x01800c90, 0x0f800ff0, COND | NO15 | HOLES},
    {"a32 load/store multiple", 0x08000000, 0x0e408000, COND | HOLES},
    {"a32 parallel", 0x06000f10, 0x0f800f10, COND | NO15 | HOLES},
    {"a32 media", 0x06800010, 0x0f800010, COND | HOLES},
    {"a32 media multiply", 0x07000010, 0x0f800010, COND | HOLES},
    {"a32 bitfield", 0x07800010, 0x0f800010, COND | HOLES},
    {"a32 movw movt", 0x03000000, 0x0fb00000, COND | NO15},
    {"a32 msr mrs", 0x0128f000, 0x0ff3fff0, COND | NO15},
    {"a32 mrs", 0x010f0000, 0x0fff0fff, COND | NO15},
    {"t16 shift add sub", 0x0000, 0xe000, T16},
    {"t16 immediate", 0x2000, 0xe000, T16},
    {"t16 dp", 0x4000, 0xfc00, T16},
    {"t16 high registers", 0x4400, 0xfc00, T16 | NO15 | HOLES},
    {"t16 load/store register", 0x5000, 0xf000, T16},
    {"t16 load/store", 0x6000, 0xe000, T16},
    {"t16 load/store half sp", 0x8000, 0xe000, T16},
    {"t16 adr", 0xa000, 0xf000, T16},
    {"t16 extend", 0xb200, 0xff00, T16},
    {"t16 reverse", 0xba00, 0xff00, T16 | HOLES},
    {"t16 push pop", 0xb400, 0xf700, T16 | HOLES},
    {"t16 multiple", 0xc000, 0xf000, T16 | HOLES},
    {"t16 add sp", 0xb000, 0xff00, T16},
    {"it t16 shift add sub", 0x0000, 0xe000, T16 | IT},
    {"it t16 dp", 0x4000, 0xfc00, T16 | IT},
    {"it t16 load/store", 0x6000, 0xe000, T16 | IT},
    {"t32 dp shifted", 0xea000000, 0xfe000000, T32 | HOLES},
    {"t32 dp immediate", 0xf0000000, 0xfa008000, T32 | HOLES},
    {"t32 dp plain immediate", 0xf2000000, 0xfa008000, T32 | HOLES},
    {"it t32 dp shifted", 0xea000000, 0xfe000000, T32 | IT | HOLES},
    {"t32 load/store", 0xf8000000, 0xfe000000, T32 | HOLES},
    {"it t32 load/store", 0xf8000000, 0xfe000000, T32 | IT | HOLES},
    {"t32 dual exclusive", 0xe8400000, 0xfe400000, T32 | HOLES},
    {"t32 multiple", 0xe8000000, 0xfe408000, T32 | HOLES},
    {"t32 dp register", 0xfa00f000, 0xff00f000, T32 | HOLES},
    {"t32 multiply", 0xfb000000, 0xff000000, T32 | HOLES},
    {"vfp dp single", 0xee000a00, 0xff000f10, NAN_ANY | HOLES},
    {"vfp dp double", 0xee000b00, 0xff000f10, NAN_ANY | HOLES},
    {"vfp dp other", 0xeeb00a40, 0xffb00e50, NAN_ANY | HOLES},
    {"vfp conditional", 0x0e000a00, 0x0f000e10, COND | NAN_ANY | HOLES},
    {"vfp unconditional", 0xfe000a00, 0xff000e10, NAN_ANY | HOLES},
    {"vfp transfer", 0xee000a10, 0xff000e1f, HOLES},
    {"vfp transfer two", 0xec400a10, 0xffe00ed0, HOLES},
    {"vfp load/store", 0xec000a00, 0xfe000e00, HOLES},
    {"vfp load/store multiple", 0xec800a00, 0xffc00ef0, HOLES},
    {"it vfp", 0xee000a00, 0xff000e10, T32 | IT | NAN_ANY | HOLES},
    {"neon three same", 0xf2000000, 0xfe800000, HOLES},
    {"neon three same float", 0xf2000c00, 0xfe900c00, HOLES},
    {"neon three different", 0xf2800000, 0xfe800050, HOLES},
    {"neon scalar", 0xf2800040, 0xfe800050, HOLES},
    {"neon ext", 0xf2b00000, 0xffb00010, HOLES},
    {"neon misc", 0xf3b00000, 0xffb00810, HOLES},
    {"neon table dup", 0xf3b00800, 0xffb00810, HOLES},
    {"neon immediate", 0xf2800010, 0xfeb80090, HOLES},
    {"neon shift", 0xf2800010, 0xfe800010, HOLES},
    {"neon load/store", 0xf4000000, 0xff100000, HOLES},
    {"neon t32 three same", 0xef000000, 0xef800000, T32 | HOLES},
    {"neon t32 load/store", 0xf9000000, 0xff100000, T32 | HOLES},
};

static int has15(uint32_t w, uint32_t mask, unsigned flags) {
    if (flags & T16) return (w >> 3 & 15) == 15 || (w & 0x87) == 0x87;
    for (unsigned at = 0; at < 20; at += 4)
        if (at != 4 && !(mask >> at & 15) && (w >> at & 15) == 15) return 1;
    return 0;
}

static int nan32(uint32_t v) { return (v & 0x7fffffff) > 0x7f800000; }
static int nan64(uint64_t v) { return (v << 1) > UINT64_C(0xffe0000000000000); }
static int same_vector(uint64_t a, uint64_t b, int any_nan) {
    if (a == b) return 1;
    if (!any_nan) return 0;
    if (nan64(a) && nan64(b)) return 1;
    uint32_t al = (uint32_t)a, bl = (uint32_t)b, ah = (uint32_t)(a >> 32), bh = (uint32_t)(b >> 32);
    return (al == bl || (nan32(al) && nan32(bl))) && (ah == bh || (nan32(ah) && nan32(bh)));
}

int main(int argc, char **argv) {
    unsigned count = argc > 1 ? (unsigned)atoi(argv[1]) : 2000, only = argc > 3 ? (unsigned)atoi(argv[3]) : ~0u;
    rng = argc > 2 ? strtoull(argv[2], NULL, 0) : UINT64_C(0x564d4941a32);
    page = mmap(NULL, 0x2000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) return perror("mmap"), 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    static unsigned char alternate[65536];
    sigaltstack(&(stack_t){.ss_sp = alternate, .ss_size = sizeof alternate}, NULL);
    struct sigaction action = {.sa_handler = on_signal, .sa_flags = SA_ONSTACK | SA_NODEFER};
    sigaction(SIGILL, &action, NULL), sigaction(SIGSEGV, &action, NULL);
    sigaction(SIGBUS, &action, NULL), sigaction(SIGTRAP, &action, NULL), sigaction(SIGALRM, &action, NULL);

    IrBlock block;
    IrInterp interp;
    ir_block_init(&block, &aarch32_ir_guest);
    ir_interp_init(&interp);
    const IrMemory mem = {.read = guest_read, .write = guest_write};
    const AArch64LiftSource source = {.fetch = fetch};
    Native *native = (Native *)(void *)(page + DATA);
    unsigned failures = 0, total = 0;
    for (unsigned c = 0; c < sizeof classes / sizeof *classes; ++c) {
        const Class *k = &classes[c];
        if (only != ~0u && only != c) continue;
        unsigned compared = 0, refused = 0, only_ir = 0, only_native = 0, bad = 0;
        uint32_t example_ir = 0, example_native = 0;
        for (unsigned i = 0; i < count; ++i) {
            uint32_t w;
            do {
                w = (rnd() & ~k->mask) | k->fixed;
                if ((k->flags & COND) && w >> 28 == 15) w ^= rnd() << 28 | 0x10000000;
                if (k->flags & T16) w &= 0xffff;
                // HLT, which stops qemu.
                if ((k->flags & T16) && (w & 0xffc0) == 0xba80) w ^= 0x80;
            } while (((k->flags & NO15) && has15(w, k->mask, k->flags)) || ((k->flags & COND) && w >> 28 == 15));
            int thumb = (k->flags & (T16 | T32)) != 0;
            code_len = 0;
            if (k->flags & IT) {
                uint16_t it = (uint16_t)(0xbf08 | (rnd() % 14) << 4);
                memcpy(code, &it, 2), code_len = 2;
            }
            uint32_t bytes = k->flags & T32 ? w >> 16 | w << 16 : w;
            memcpy(code + code_len, &bytes, k->flags & T16 ? 2 : 4);
            code_len += k->flags & T16 ? 2 : 4;
            build(thumb);

            Native start;
            memset(&start, 0, sizeof start);
            for (unsigned r = 0; r < 15; ++r)
                start.r[r] = rnd() % 3 ? (uint32_t)(uintptr_t)memory + 256 + rnd() % 512 : value();
            // Small offsets for the register-offset forms now and then.
            if (rnd() & 1) start.r[rnd() % 13] = rnd() % 64;
            start.r[13] &= ~3u;
            start.cpsr = rnd() & 0xf80f0000;
            start.fpscr = 0;
            for (unsigned r = 0; r < 32; ++r) start.d[r] = vector_value();
            for (unsigned m = 0; m < MEM; ++m) before[m] = (unsigned char)rnd();

            // The interpreter first: what leaves memory[] or the instruction is not run natively.
            static AArch64CpuState s;
            enter(&s, &start, thumb);
            memcpy(memory, before, MEM);
            touched_outside = 0;
            IrExit exit = {0};
            const AArch64LiftOptions options = {.no_optimize = (int)(i & 1)};
            char why[200];
            int failed = 0, writes_pc = 0;
            uint64_t end = aarch32_key(code_at + code_len, thumb, 0);
            for (unsigned steps = 0; steps < 3 && s.pc != end; ++steps) {
                if (aarch32_lift_block(&block, s.pc, &source, &options) || ir_check(&block, why, sizeof why)) {
                    printf("%s: %08" PRIx32 ": %s\n", k->name, w, why);
                    ir_print(&block, stdout);
                    failed = 1;
                    break;
                }
                for (uint32_t o = 0; o < block.nops; ++o)
                    writes_pc |= block.ops[o].op == IR_PUT && block.ops[o].imm == AARCH64_SLOT_X(15);
                if (ir_interp_run(&interp, &block, &s, &mem, &exit)) return printf("out of memory\n"), 1;
                if (exit.kind != IR_EXIT_JUMP) break;
            }
            if (failed) {
                if (++bad == 3) break;
                continue;
            }
            int refuses = exit.kind == IR_EXIT_TRAP && (exit.trap == IR_TRAP_ILLEGAL || exit.trap == IR_TRAP_UNIMPLEMENTED);
            if (exit.kind == IR_EXIT_FAULT || touched_outside || exit.kind == IR_EXIT_SYSCALL || (!refuses && s.pc != end)) continue;
            // UNPREDICTABLE: LDRT and its like into the pc, a VTRN, VUZP or VZIP of a register with
            // itself, SSAT16 and USAT16 with a set bit where there should be none.
            if ((k->fixed & 0xfe000000) == 0xf8000000 && (k->flags & T32) && (w & 0xff00) == 0xfe00) continue;
            if (k->fixed == 0xf3b00000 && (w & 0x30600) == 0x20000 && (w & 0x180) &&
                (w >> 12 & 15) == (w & 15) && (w >> 22 & 1) == (w >> 5 & 1))
                continue;
            if (k->fixed == 0xf2000000 && (k->flags & T32) && (w & 0x0370f0c0) == 0x03200000 && (w & 0x30)) continue;
            // UNPREDICTABLE: the pc as a destination, a doubleword loaded over its written-back base.
            if (writes_pc) continue;
            if (k->fixed == 0x000000d0 && (w >> 16 & 14) == (w >> 12 & 14)) continue;
            // UNPREDICTABLE: LDRD's register offset in a register it loads.
            if (k->fixed == 0x000000d0 && !(w & 0x00500020) && (w & 14) == (w >> 12 & 14)) continue;
            if (k->fixed == 0xe8400000 && (w & 0x01200000) && ((w >> 16 & 15) == (w >> 12 & 15) || (w >> 16 & 15) == (w >> 8 & 15))) continue;
            // UNPREDICTABLE: a store at the pc, or one of these that writes the pc back. The CPU may do
            // it, over the code that runs, and then goes on anywhere (even past the alarm's signal).
            if (k->fixed == 0xe8400000 && (w >> 16 & 15) == 15 && ((w & 0x00200000) || !(w & 0x00100000))) continue;
            Native model;
            leave(&s, &model);
            memcpy(after, memory, MEM);

            *native = start;
            memcpy(memory, before, MEM);
            int signal = run_native();
            if (refuses || signal == SIGILL) {
                if (refuses && signal == SIGILL) ++refused;
                else if (refuses) ++only_native, example_native = w;
                else ++only_ir, example_ir = w;
                continue;
            }
            // The CPU wants a word-aligned address for these; Linux makes up for it (SIGBUS is
            // qemu's answer), and so does the front end.
            if (signal == SIGBUS) continue;
            ++compared;
            const uint32_t flags = 0xf80f0000;
            // The sticky exceptions are not kept (section 5); QC is.
            const uint32_t fp = 0xf8000000;
            int same = !signal && !memcmp(native->r, model.r, sizeof model.r) &&
                       (native->cpsr & flags) == (model.cpsr & flags) && (native->fpscr & fp) == (model.fpscr & fp) &&
                       !memcmp(memory, after, MEM);
            for (unsigned r = 0; r < 32; ++r) same &= same_vector(native->d[r], model.d[r], k->flags & NAN_ANY);
            if (same) continue;
            if (++bad > 3) continue;
            printf("%s: %08" PRIx32 " differs (signal %d)\n", k->name, w, signal);
            for (unsigned r = 0; r < 15; ++r)
                if (native->r[r] != model.r[r])
                    printf("  r%u %08" PRIx32 " -> cpu %08" PRIx32 " ir %08" PRIx32 "\n", r, start.r[r], native->r[r], model.r[r]);
            if ((native->cpsr ^ model.cpsr) & flags)
                printf("  cpsr %08" PRIx32 " -> cpu %08" PRIx32 " ir %08" PRIx32 "\n", start.cpsr, native->cpsr, model.cpsr);
            if ((native->fpscr ^ model.fpscr) & fp) printf("  fpscr cpu %08" PRIx32 " ir %08" PRIx32 "\n", native->fpscr, model.fpscr);
            for (unsigned r = 0; r < 32; ++r)
                if (!same_vector(native->d[r], model.d[r], k->flags & NAN_ANY))
                    printf("  d%u cpu %016" PRIx64 " ir %016" PRIx64 "\n", r, native->d[r], model.d[r]);
            if (memcmp(memory, after, MEM)) printf("  memory\n");
        }
        // A class whose instructions never ran tests nothing.
        int broken = bad || !compared || (!(k->flags & HOLES) && (only_ir || only_native));
        printf("%2u %-30s %6u compared %6u refused%s", c, k->name, compared, refused, broken ? "  FAILED" : "");
        if (only_ir) printf("  %u refused by the CPU alone (%08" PRIx32 ")", only_ir, example_ir);
        if (only_native) printf("  %u by the front end alone (%08" PRIx32 ")", only_native, example_native);
        printf("\n");
        failures += (unsigned)broken;
        total += compared;
    }
    ir_interp_destroy(&interp);
    ir_block_destroy(&block);
    printf("%u instructions compared, %u classes failed\n", total, failures);
    return failures != 0;
}
