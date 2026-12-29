// Differential test of 32-bit code (compatibility mode, CS 0x23) in a 64-bit process: generates
// random 32-bit code, runs it, and prints what it left: the registers and flags, the x87, SSE and
// vector state, the data and stack it wrote, the 64-bit registers 32-bit code cannot reach (r8 to
// r15, xmm8 to xmm15, which must come back as they were), or the signal it raised with the state it
// raised it in. The host kernel runs it natively; the worker translates it (arch/x86_64/compat.h).
// The two outputs must be the same line for line (tests/linux/compat_fuzz.sh compares them and
// narrows a difference down to the first unit of code that differs).
//
// A case is a prologue (registers, flags, vector registers), a sequence of units, and an epilogue
// that stores the state and far-jumps back to 64-bit code. A unit is a short, self-contained piece of
// code: one instruction with the moves that give its memory operand a valid address, or a construct
// (a loop, a call and its subroutine, a branch over code, code that rewrites code ahead of it).
// Every case derives from (seed, case number) alone, so a case can be run, cut short or dumped by
// itself, and the generator draws nothing from the CPU it runs on: isa= says which instructions
// it may use.
//
//   compat_fuzz [seed=N] [count=N] [first=N] [units=N] [trunc=N] [isa=sse|avx2|avx512]
//               [only=CAT,...] [skip=CAT,...] [add=CAT,...] [slots=N] [xhigh=zero] [defined]
//               [hot=N] [dump] [data]
//
// hot=N, for an engine that translates only code that runs often and that nothing can write: a
// case's code is made read-only once it is there and runs N times, each from the same state; the last
// run is the one printed. A case that rewrites its own code faults then (skip=smc leaves them out).
//
// defined, for an engine that computes results itself rather than on the CPU: no result the
// architecture leaves to the CPU. Each unit ends with an instruction that defines every arithmetic
// flag (SHLD, BSR and the like do not), and SHLD and SHRD of 16 bits (by more) and the x87's
// transcendental functions (the last bit) are left out, as is SHA, which the CPU x86-64-v3 has not.
// trunc=N keeps the first N units of each case (the narrowing); dump prints each case's code in
// hex, with the offset of each unit, for objdump -D -b binary -mi386.
//
// Built static and fixed-address (-no-pie): the code and data 32-bit code reaches are below 4 GiB.

#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#define CODE_BASE 0x20000000u
#define CODE_SLOT 0x4000u
// Each case has a slot of its own, until they come round again (slots=N, fewer): code written over
// many times over makes its pages checked (engine/shadow/watch.h), whose code checks its bytes when
// it is entered, so a store into the rest of the block it runs in is seen only on the next entry.
#define CODE_SLOTS 4096u
#define CODE_JIT 0x3000u // within a slot: code that the case's code writes and then calls
#define DATA_BASE 0x32000000u
#define DATA_SIZE 0x10000u // followed by an unmapped page
#define STACK_BASE 0x33000000u
#define STACK_SIZE 0x10000u
#define STACK_START (STACK_BASE + 0x8000u)
#define OUT_BASE 0x34000000u   // what the epilogue stores
#define OUT_SIZE 0x1000u
#define INIT_BASE 0x34001000u  // what the prologue loads into vector registers
#define RO_BASE 0x35000000u    // a read-only page
#define HOLE_BASE 0x36000000u  // never mapped

// OUT layout.
#define OUT_GPR 0x000u   // eax ecx edx ebx esp ebp esi edi
#define OUT_FLAGS 0x020u
#define OUT_SEG 0x024u   // es cs ss ds fs gs, 16 bits each
#define OUT_HIGH 0x040u  // r8..r15 (stored by 64-bit code)
#define OUT_FX 0x100u    // FNSAVE (108 bytes), then MXCSR at OUT_FX + 0x70
#define OUT_VEC 0x300u   // ymm or zmm 0..7, 64 bytes each
#define OUT_K 0x500u     // k0..k7
#define OUT_XHIGH 0x600u // xmm8..15 or ymm8..15 (stored by 64-bit code), 32 bytes each
// INIT layout.
#define INIT_VEC 0x000u  // 8 x 64 bytes
#define INIT_K 0x200u    // 8 x 8 bytes
#define INIT_MASK 0x240u // 16 dwords of 0x3f, gather indices are masked with it

enum {
    CAT_GPR, CAT_BCD, CAT_STRING, CAT_STACK, CAT_CONTROL, CAT_FAR, CAT_SEG, CAT_X87, CAT_FPENV, CAT_SSE, CAT_AVX,
    CAT_AVX512, CAT_SMC, CAT_FAULT, CAT_INT80, CAT_TF, CAT_O16STACK, CAT_ADDR16, CAT_XSAVE, CAT_CSW, CAT_VVVV,
    CAT_COUNT
};
static const char *const cat_names[CAT_COUNT] = {"gpr", "bcd",  "string", "stack", "control", "far", "seg",
                                                 "x87", "fpenv", "sse", "avx", "avx512", "smc", "fault",
                                                 "int80", "tf", "o16stack", "addr16", "xsave", "csw", "vvvv"};
static unsigned enabled;
static int isa; // 0 sse4.2, 1 avx2, 2 avx512
static int opt_defined;

// ---------------------------------------------------------------------------------------------
// Random numbers.

static uint64_t rng;
static uint32_t rnd(void) {
    uint64_t z = (rng += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return (uint32_t)((z ^ (z >> 31)) >> 32);
}
static uint32_t below(uint32_t n) { return n ? rnd() % n : 0; }
static int chance(unsigned percent) { return below(100) < percent; }
static int on(int cat) { return (enabled >> cat) & 1u; }

// ---------------------------------------------------------------------------------------------
// Emission. P points into the case's code slot itself, so (uint32_t)P is the code's address.

static uint8_t *P, *code_end;
static int overflow;
static void b(unsigned x) {
    if (P < code_end) *P++ = (uint8_t)x;
    else overflow = 1;
}
static void w16(unsigned x) { b(x & 0xff), b((x >> 8) & 0xff); }
static void d32(uint32_t x) { w16(x & 0xffff), w16(x >> 16); }
static uint32_t here(void) { return (uint32_t)(uintptr_t)P; }
static void patch32(uint8_t *at, uint32_t x) { memcpy(at, &x, 4); }

enum { EAX, ECX, EDX, EBX, ESP, EBP, ESI, EDI };
#define BIT(r) (1u << (r))
// Registers the current unit must not write (a loop's ECX, a frame's EBP); ESP always.
static unsigned R;
static int nest; // within a construct's body (simple_units)
static int free_reg(unsigned avoid) {
    unsigned busy = R | avoid | BIT(ESP), n = 0;
    int list[8];
    for (int r = 0; r < 8; ++r)
        if (!(busy & BIT(r))) list[n++] = r;
    return n ? list[below(n)] : -1;
}
static int is_free(int r) { return !(R & BIT(r)) && r != ESP; }
static void mov_imm(int r, uint32_t v) { b(0xb8 + r), d32(v); }

// ---------------------------------------------------------------------------------------------
// Memory operands: an address in the data window (or on the stack) in one of the encodings 32-bit
// code has, with the moves that set its registers emitted first.

typedef struct {
    uint8_t modrm, sib;
    int has_sib, dsize;
    uint32_t disp;
    unsigned used; // registers the address uses
    uint32_t addr; // its address, when it is in the data window
} Mem;

#define MISALIGN 0x8000u
static void make_mem(Mem *m, unsigned size, unsigned align, int write, unsigned n8, unsigned avoid) {
    memset(m, 0, sizeof *m);
    uint32_t o = 0x1000u + below(0xd000u - size);
    unsigned a = align & ~MISALIGN;
    if (a > 1) o &= ~(a - 1);
    if (align & MISALIGN) o += 4;
    uint32_t addr = DATA_BASE + o;
    m->addr = addr;
    unsigned busy = avoid;
    int form = (int)below(11), b1, b2;
    if (a > 1 && (form == 6 || form == 9)) form = 0; // the stack's alignment is not known here
#define TAKE(v, extra) ((v) = free_reg(busy | (extra)), (v) >= 0 ? (busy |= BIT(v), m->used |= BIT(v), 1) : 0)
retry:
    switch (form) {
    case 1: // [base]
        if (!TAKE(b1, BIT(EBP))) goto absolute;
        mov_imm(b1, addr);
        m->modrm = (uint8_t)b1;
        return;
    case 2: case 7: // [base + disp8]
        if (!n8) { form = 3; goto retry; }
        if (form == 7 && is_free(EBP) && !(busy & BIT(EBP))) b1 = EBP, busy |= BIT(EBP), m->used |= BIT(EBP);
        else if (!TAKE(b1, 0)) goto absolute;
        {
            int8_t d = (int8_t)rnd();
            mov_imm(b1, addr - (uint32_t)((int32_t)d * (int32_t)n8));
            m->modrm = (uint8_t)(0x40 | b1), m->disp = (uint8_t)d, m->dsize = 1;
        }
        return;
    case 3: // [base + disp32], with any disp32: the sum wraps
        if (!TAKE(b1, 0)) goto absolute;
        m->disp = rnd(), m->dsize = 4;
        mov_imm(b1, addr - m->disp);
        m->modrm = (uint8_t)(0x80 | b1);
        return;
    case 4: case 10: { // [base + index * scale + disp]
        if (!TAKE(b1, 0) || !TAKE(b2, 0)) goto absolute;
        unsigned s = below(4), mod = form == 10 ? 0 : below(3);
        if (mod == 1 && !n8) mod = 2;
        if (b1 == EBP && mod == 0) mod = 2;
        uint32_t iv = form == 10 || chance(40) ? rnd() : below(64), dv = 0;
        if (mod == 1) {
            int8_t d = (int8_t)rnd();
            m->disp = (uint8_t)d, m->dsize = 1, dv = (uint32_t)((int32_t)d * (int32_t)n8);
        } else if (mod == 2) m->disp = dv = rnd(), m->dsize = 4;
        mov_imm(b2, iv);
        mov_imm(b1, addr - (iv << s) - dv);
        m->modrm = (uint8_t)(mod << 6 | 4), m->sib = (uint8_t)(s << 6 | b2 << 3 | b1), m->has_sib = 1;
        return;
    }
    case 5: { // [index * scale + disp32]: no base
        if (!TAKE(b2, 0)) goto absolute;
        unsigned s = below(4);
        uint32_t iv = below(256);
        mov_imm(b2, iv);
        m->modrm = 0x04, m->sib = (uint8_t)(s << 6 | b2 << 3 | 5), m->has_sib = 1;
        m->disp = addr - (iv << s), m->dsize = 4;
        return;
    }
    case 6: // [esp + disp]: the stack at ESP and above (below ESP is not the program's: a signal
            // frame may land there at any time); written only at the top level, where it holds no
            // return address
        if (write && nest) goto absolute;
        m->addr = 0;
        m->sib = (uint8_t)(below(4) << 6 | 0x24), m->has_sib = 1; // index 100: none, whatever the scale
        if (n8) m->modrm = 0x44, m->disp = below(128), m->dsize = 1;
        else m->modrm = 0x84, m->disp = below(512), m->dsize = 4;
        return;
    case 8: { // SIB without an index, base and disp
        if (!TAKE(b1, 0)) goto absolute;
        unsigned mod = n8 ? 1 + below(2) : 2;
        uint32_t dv;
        if (mod == 1) {
            int8_t d = (int8_t)rnd();
            m->disp = (uint8_t)d, m->dsize = 1, dv = (uint32_t)((int32_t)d * (int32_t)n8);
        } else m->disp = dv = rnd(), m->dsize = 4;
        mov_imm(b1, addr - dv);
        m->modrm = (uint8_t)(mod << 6 | 4), m->sib = (uint8_t)(below(4) << 6 | 4 << 3 | b1), m->has_sib = 1;
        return;
    }
    case 9: // [esp]
        if (write && nest) goto absolute;
        m->addr = 0;
        m->modrm = 0x04, m->sib = (uint8_t)(below(4) << 6 | 0x24), m->has_sib = 1;
        return;
    default:
    absolute: // [disp32]
        m->modrm = 0x05, m->disp = addr, m->dsize = 4, m->addr = addr;
        return;
    }
#undef TAKE
}
static void put_mem(const Mem *m, unsigned reg) {
    b(m->modrm | (reg & 7u) << 3);
    if (m->has_sib) b(m->sib);
    if (m->dsize == 1) b(m->disp);
    else if (m->dsize == 4) d32(m->disp);
}

// A register or memory operand.
typedef struct {
    int mem, reg;
    Mem m;
} RM;
static int pick_w(unsigned size, unsigned avoid) {
    if (size != 1) return free_reg(avoid);
    for (int i = 0; i < 16; ++i) {
        int r = (int)below(8);
        if (!((R | avoid) & BIT(r & 3))) return r;
    }
    return -1;
}
static void make_rm(RM *x, unsigned size, int write, unsigned avoid) {
    if (chance(45)) {
        int r = write ? pick_w(size, avoid) : (int)below(8);
        if (r >= 0) {
            x->mem = 0, x->reg = r;
            return;
        }
    }
    x->mem = 1;
    make_mem(&x->m, size, 1, write, 1, avoid);
}
static void put_rm(const RM *x, unsigned reg) {
    if (x->mem) put_mem(&x->m, reg);
    else b(0xc0 | (reg & 7u) << 3 | (unsigned)x->reg);
}
// A segment override: ES, SS, DS, or CS, whose segment cannot be written (#GP); with write set,
// CS only when the csw category is on.
static void seg_prefix_for(int write) {
    static const uint8_t segs[4] = {0x26, 0x36, 0x3e, 0x2e};
    b(segs[below(write && !on(CAT_CSW) ? 3 : 4)]);
}
#define seg_prefix() seg_prefix_for(0)
// Prefixes in front of an instruction with operand x: a segment override now and then, 66, LOCK.
static void prefixes_for(const RM *x, int o16, int lock, int write) {
    if (x && x->mem && chance(10)) seg_prefix_for(write);
    if (o16) b(0x66);
    if (lock) b(0xf0);
}
// Most prefixed instructions write their r/m operand; the ones that only read it say so.
#define prefixes(x, o16, lock) prefixes_for(x, o16, lock, 1)
static unsigned op_size(void) { return chance(25) ? 1 : chance(20) ? 2 : 4; }

// ---------------------------------------------------------------------------------------------
// Units. Each returns 1 when it emitted something; one that returns 0 is rewound (unit()).

typedef enum { SIMPLE, STACK, CONTROL } Kind;
static int stack_depth; // bytes pushed by top-level units, so that ESP stays in the stack
static void simple_units(int n);

static int u_alu(void) {
    unsigned op = below(8), form = below(6);
    int cmp = op == 7;
    if (form <= 3) {
        unsigned size = form & 1 ? (chance(20) ? 2 : 4) : 1;
        int rm_w = form < 2 && !cmp, reg_w = form >= 2 && !cmp;
        int reg = reg_w ? pick_w(size, 0) : (int)below(8);
        if (reg < 0) return 0;
        RM x;
        make_rm(&x, size, rm_w, 0);
        prefixes(&x, size == 2, rm_w && x.mem && chance(25));
        b(op * 8 + form);
        put_rm(&x, (unsigned)reg);
    } else if (form == 4) {
        if (!cmp && !is_free(EAX)) return 0;
        unsigned size = op_size();
        if (size == 2) b(0x66);
        b(op * 8 + (size == 1 ? 4 : 5));
        if (size == 1) b(rnd());
        else if (size == 2) w16(rnd());
        else d32(rnd());
    } else {
        unsigned size = op_size();
        RM x;
        make_rm(&x, size, !cmp, 0);
        prefixes(&x, size == 2, !cmp && x.mem && chance(25));
        unsigned opcode = size == 1 ? (chance(15) ? 0x82 : 0x80) : chance(50) ? 0x83 : 0x81;
        b(opcode);
        put_rm(&x, op);
        if (opcode != 0x81) b(rnd());
        else if (size == 2) w16(rnd());
        else d32(rnd());
    }
    return 1;
}

static int u_incdec(void) {
    if (chance(40)) {
        int r = free_reg(0);
        if (r < 0) return 0;
        if (chance(15)) b(0x66);
        b((chance(50) ? 0x40u : 0x48u) + (unsigned)r);
        return 1;
    }
    unsigned size = op_size();
    RM x;
    make_rm(&x, size, 1, 0);
    prefixes(&x, size == 2, x.mem && chance(25));
    b(size == 1 ? 0xfe : 0xff);
    put_rm(&x, below(2));
    return 1;
}

static int u_mov(void) {
    switch (below(7)) {
    case 0: case 1: { // 88..8B
        unsigned size = op_size();
        int to_reg = chance(50);
        int reg = to_reg ? pick_w(size, 0) : (int)below(8);
        if (reg < 0) return 0;
        RM x;
        make_rm(&x, size, !to_reg, 0);
        prefixes(&x, size == 2, 0);
        b(0x88 + (to_reg ? 2u : 0u) + (size != 1));
        put_rm(&x, (unsigned)reg);
        return 1;
    }
    case 2: { // B0+r, B8+r
        unsigned size = op_size();
        int r = pick_w(size, 0);
        if (r < 0) return 0;
        if (size == 2) b(0x66);
        b((size == 1 ? 0xb0u : 0xb8u) + (unsigned)r);
        if (size == 1) b(rnd());
        else if (size == 2) w16(rnd());
        else d32(rnd());
        return 1;
    }
    case 3: { // C6, C7
        unsigned size = op_size();
        RM x;
        make_rm(&x, size, 1, 0);
        prefixes(&x, size == 2, 0);
        b(size == 1 ? 0xc6 : 0xc7);
        put_rm(&x, 0);
        if (size == 1) b(rnd());
        else if (size == 2) w16(rnd());
        else d32(rnd());
        return 1;
    }
    case 4: { // A0..A3: moffs
        unsigned size = op_size();
        int load = chance(50);
        if (load && !is_free(EAX)) return 0;
        if (chance(10)) seg_prefix_for(!load);
        if (size == 2) b(0x66);
        b(0xa0 + (load ? 0u : 2u) + (size != 1));
        d32(DATA_BASE + 0x1000u + below(0xd000u));
        return 1;
    }
    default: { // LEA with any encoding, of whatever the registers hold: no memory access
        int r = free_reg(0);
        if (r < 0) return 0;
        if (chance(10)) b(0x66);
        b(0x8d);
        unsigned mod = below(3), rm = below(8), sib = rnd() & 0xff;
        b(mod << 6 | (unsigned)r << 3 | rm);
        if (rm == 4) b(sib);
        if (mod == 1) b(rnd());
        else if (mod == 2 || (mod == 0 && (rm == 5 || (rm == 4 && (sib & 7) == 5)))) d32(rnd());
        return 1;
    }
    }
}

static int u_test_xchg(void) {
    unsigned size = op_size();
    switch (below(3)) {
    case 0: { // TEST r/m, r
        RM x;
        make_rm(&x, size, 0, 0);
        prefixes(&x, size == 2, 0);
        b(size == 1 ? 0x84 : 0x85);
        put_rm(&x, below(8));
        return 1;
    }
    case 1: { // XCHG r/m, r (locked with memory)
        int reg = pick_w(size, 0);
        if (reg < 0) return 0;
        RM x;
        make_rm(&x, size, 1, 0);
        prefixes(&x, size == 2, x.mem && chance(20));
        b(size == 1 ? 0x86 : 0x87);
        put_rm(&x, (unsigned)reg);
        return 1;
    }
    default: { // 90+r
        int r = free_reg(0);
        if (r < 0 || !is_free(EAX)) return 0;
        if (chance(15)) b(0x66);
        b(0x90u + (unsigned)r);
        return 1;
    }
    }
}

static int u_shift(void) {
    unsigned size = op_size(), ext = below(8), kind = below(3);
    if (kind == 2) {
        if (!is_free(ECX)) return 0;
        b(0xb1), b(chance(70) ? below(33) : rnd());
    }
    RM x;
    make_rm(&x, size, 1, kind == 2 ? BIT(ECX) : 0);
    prefixes(&x, size == 2, 0);
    b((kind == 0 ? 0xc0u : kind == 1 ? 0xd0u : 0xd2u) + (size != 1));
    put_rm(&x, ext);
    if (kind == 0) b(chance(70) ? below(33) : rnd());
    return 1;
}

static int u_shxd(void) {
    unsigned size = chance(20) && !opt_defined ? 2 : 4;
    int cl = chance(50);
    if (cl) {
        if (!is_free(ECX)) return 0;
        b(0xb1), b(chance(70) ? below(33) : rnd());
    }
    RM x;
    make_rm(&x, size, 1, cl ? BIT(ECX) : 0);
    prefixes(&x, size == 2, 0);
    b(0x0f), b((chance(50) ? 0xa4u : 0xacu) + (cl ? 1u : 0u));
    put_rm(&x, below(8));
    if (!cl) b(chance(70) ? below(33) : rnd());
    return 1;
}

static int u_bt(void) {
    unsigned size = chance(20) ? 2 : 4, op = below(4);
    int write = op != 0;
    RM x;
    make_rm(&x, size, write, 0);
    if (chance(50)) { // bit offset in a register: a memory operand's bit string reaches past it
        int r = (int)below(8);
        if (x.mem) {
            if (!x.m.addr) return 0; // the bit string may reach below ESP
            r = free_reg(x.m.used);
            if (r < 0) return 0;
            mov_imm(r, (uint32_t)((int)below(1024) - 512));
        }
        prefixes(&x, size == 2, write && x.mem && chance(30));
        static const uint8_t ops[4] = {0xa3, 0xab, 0xb3, 0xbb};
        b(0x0f), b(ops[op]);
        put_rm(&x, (unsigned)r);
    } else {
        prefixes(&x, size == 2, write && x.mem && chance(30));
        b(0x0f), b(0xba);
        put_rm(&x, 4 + op);
        b(rnd());
    }
    return 1;
}

static int u_muldiv(void) {
    unsigned size = op_size(), ext = 2 + below(6);
    if (ext >= 4 && (!is_free(EAX) || (size != 1 && !is_free(EDX)))) return 0;
    if (ext >= 6 && (chance(90) || !on(CAT_FAULT))) {
        // A divisor that is not 0 and a dividend whose quotient fits.
        int idiv = ext == 7;
        uint32_t mask = size == 1 ? (idiv ? 0x7fu : 0xffu) : size == 2 ? (idiv ? 0x7fffu : 0xffffu)
                                                                    : (idiv ? 0x7fffffffu : 0xffffffffu);
        b(0x25), d32(mask);              // and eax, mask
        if (size != 1) b(0x31), b(0xd2); // xor edx, edx
        RM x;
        if (chance(50)) {
            int r = free_reg(BIT(EAX) | BIT(EDX));
            if (r < 0 || (size == 1 && r > EBX)) return 0;
            mov_imm(r, rnd() | 1u);
            x.mem = 0, x.reg = r;
        } else {
            x.mem = 1;
            make_mem(&x.m, size, 1, 1, 1, BIT(EAX) | BIT(EDX));
            if (size == 2) b(0x66);
            b(size == 1 ? 0xc6 : 0xc7);
            put_mem(&x.m, 0);
            if (size == 1) b(rnd() | 1u);
            else if (size == 2) w16(rnd() | 1u);
            else d32(rnd() | 1u);
        }
        prefixes(&x, size == 2, 0);
        b(size == 1 ? 0xf6 : 0xf7);
        put_rm(&x, ext);
        return 1;
    }
    RM x; // DIV and IDIV here may divide by 0 or overflow: SIGFPE
    make_rm(&x, size, ext < 4, ext >= 4 ? BIT(EAX) | BIT(EDX) : 0);
    prefixes(&x, size == 2, ext < 4 && x.mem && chance(25));
    b(size == 1 ? 0xf6 : 0xf7);
    put_rm(&x, ext);
    return 1;
}

static int u_imul(void) {
    unsigned size = chance(20) ? 2 : 4, form = below(3);
    int reg = free_reg(0);
    if (reg < 0) return 0;
    RM x;
    make_rm(&x, size, 0, 0);
    prefixes(&x, size == 2, 0);
    if (form == 0) b(0x0f), b(0xaf);
    else b(form == 1 ? 0x69 : 0x6b);
    put_rm(&x, (unsigned)reg);
    if (form == 1) {
        if (size == 2) w16(rnd());
        else d32(rnd());
    } else if (form == 2) b(rnd());
    return 1;
}

static int u_movx(void) {
    unsigned size = chance(15) ? 2 : 4, src = chance(50) ? 1 : 2;
    int reg = free_reg(0);
    if (reg < 0) return 0;
    RM x;
    make_rm(&x, src, 0, 0);
    prefixes(&x, size == 2, 0);
    b(0x0f), b((chance(50) ? 0xb6u : 0xbeu) + (src == 2));
    put_rm(&x, (unsigned)reg);
    return 1;
}

static int u_bits(void) {
    int reg = free_reg(0);
    if (reg < 0) return 0;
    unsigned k = below(6);
    if (k == 0) { // BSWAP
        b(0x0f), b(0xc8u + (unsigned)reg);
        return 1;
    }
    unsigned size = chance(20) ? 2 : 4;
    RM x;
    make_rm(&x, size, 0, 0);
    static const uint8_t ops[5][2] = {{0, 0xbc}, {0, 0xbd}, {0xf3, 0xbc}, {0xf3, 0xbd}, {0xf3, 0xb8}};
    if (x.mem && chance(10)) seg_prefix();
    if (size == 2) b(0x66);
    if (ops[k - 1][0]) b(ops[k - 1][0]);
    b(0x0f), b(ops[k - 1][1]);
    put_rm(&x, (unsigned)reg);
    return 1;
}

static int u_cond(void) {
    unsigned cc = below(16);
    if (chance(50)) { // CMOVcc
        unsigned size = chance(20) ? 2 : 4;
        int reg = free_reg(0);
        if (reg < 0) return 0;
        RM x;
        make_rm(&x, size, 0, 0);
        prefixes(&x, size == 2, 0);
        b(0x0f), b(0x40 + cc);
        put_rm(&x, (unsigned)reg);
    } else { // SETcc: the reg field is not used
        RM x;
        make_rm(&x, 1, 1, 0);
        prefixes(&x, 0, 0);
        b(0x0f), b(0x90 + cc);
        put_rm(&x, below(8));
    }
    return 1;
}

static int u_atomic(void) {
    switch (below(3)) {
    case 0: { // XADD
        unsigned size = op_size();
        int reg = pick_w(size, 0);
        if (reg < 0) return 0;
        RM x;
        make_rm(&x, size, 1, 0);
        prefixes(&x, size == 2, x.mem && chance(50));
        b(0x0f), b(size == 1 ? 0xc0 : 0xc1);
        put_rm(&x, (unsigned)reg);
        return 1;
    }
    case 1: { // CMPXCHG
        if (!is_free(EAX)) return 0;
        unsigned size = op_size();
        RM x;
        make_rm(&x, size, 1, 0);
        prefixes(&x, size == 2, x.mem && chance(50));
        b(0x0f), b(size == 1 ? 0xb0 : 0xb1);
        put_rm(&x, below(8));
        return 1;
    }
    default: { // CMPXCHG8B
        if (!is_free(EAX) || !is_free(EDX)) return 0;
        Mem m;
        make_mem(&m, 8, 1, 1, 1, BIT(EAX) | BIT(EDX)); // set after it
        if (chance(40) && m.addr) { // the comparison that succeeds
            b(0xa1), d32(m.addr);                  // mov eax, [addr]
            b(0x8b), b(0x15), d32(m.addr + 4);     // mov edx, [addr + 4]
        }
        if (chance(50)) b(0xf0);
        b(0x0f), b(0xc7);
        put_mem(&m, 1);
        return 1;
    }
    }
}

static int u_flags(void) {
    static const uint8_t plain[] = {0xf5, 0xf8, 0xf9, 0xfc, 0xfd, 0x9e};
    unsigned k = below(5);
    if (k <= 1) {
        b(plain[below(sizeof plain)]);
        return 1;
    }
    if (!is_free(EAX)) return 0;
    if (k == 2) {
        b(0x9f); // LAHF
        return 1;
    }
    if (chance(20)) b(0x66);
    if (below(2)) b(0x98); // CBW, CWDE
    else {
        if (!is_free(EDX)) return 0;
        b(0x99); // CWD, CDQ
    }
    return 1;
}

static int u_bcd(void) {
    if (!is_free(EAX)) return 0;
    static const uint8_t ops[] = {0x27, 0x2f, 0x37, 0x3f, 0xd6};
    unsigned k = below(7);
    if (chance(40)) b(0xb0), b(rnd()); // mov al, imm: values BCD has an answer for
    if (k < 5) b(ops[k]);
    else {
        b(k == 5 ? 0xd4 : 0xd5);
        b(chance(60) ? 10 : (k == 5 && !on(CAT_FAULT)) ? rnd() | 1u : rnd());
    }
    return 1;
}

static int u_xlat(void) {
    if (!is_free(EAX) || !is_free(EBX)) return 0;
    mov_imm(EBX, DATA_BASE + 0x1000u + below(0xd000u));
    if (chance(20)) seg_prefix();
    b(0xd7);
    return 1;
}

static int u_string(void) {
    if (!is_free(EAX) || !is_free(ECX) || !is_free(ESI) || !is_free(EDI)) return 0;
    static const uint8_t ops[] = {0xa4, 0xa5, 0xa6, 0xa7, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf};
    uint8_t op = ops[below(sizeof ops)];
    int compare = op == 0xa6 || op == 0xa7 || op == 0xae || op == 0xaf;
    int rep = chance(70), o16 = (op & 1) && chance(20);
    b(chance(50) ? 0xfc : 0xfd);
    mov_imm(ECX, rep ? below(41) : rnd());
    uint32_t si = DATA_BASE + 0x2000u + below(0x4000u), di = DATA_BASE + 0x8000u + below(0x4000u);
    if (compare && chance(30)) di = si; // equal for as long as the count
    mov_imm(ESI, si);
    mov_imm(EDI, di);
    mov_imm(EAX, rnd());
    if ((op == 0xa4 || op == 0xa5 || op == 0xa6 || op == 0xa7 || op == 0xac || op == 0xad) && chance(20)) seg_prefix();
    if (o16) b(0x66);
    if (rep) b(compare && chance(50) ? 0xf2 : 0xf3);
    b(op);
    return 1;
}

static int u_addr16(void) { // 0x67 in 32-bit code: 16-bit addressing (si, di, cx; [bx+si] ...)
    if (!is_free(EAX) || !is_free(ECX) || !is_free(ESI) || !is_free(EDI) || !is_free(EBX)) return 0;
    switch (below(3)) {
    case 0: // a string instruction through SI and DI: an address below 64 KiB, unmapped
        mov_imm(ECX, below(4));
        b(0x67), b(0xf3), b(0xa4);
        return 1;
    case 1: // JCXZ
        mov_imm(ECX, 0x10000u * below(2) + below(2));
        b(0x67), b(0xe3), b(0);
        return 1;
    default: // LEA through BX and SI
        b(0x67), b(0x8d), b(0x00 | (unsigned)free_reg(0) << 3);
        return 1;
    }
}

static int u_seg(void) {
    switch (below(6)) {
    case 0: { // MOV r/m, Sreg
        unsigned sreg = below(6);
        RM x;
        int r = free_reg(0);
        if (r < 0) return 0;
        if (chance(30)) {
            x.mem = 1;
            make_mem(&x.m, 2, 1, 1, 1, 0);
        } else x.mem = 0, x.reg = r;
        prefixes(&x, chance(30), 0);
        b(0x8c);
        put_rm(&x, sreg);
        return 1;
    }
    case 1: { // MOV Sreg, r/m: DS, ES, SS with the user data selector
        int r = free_reg(0);
        if (r < 0) return 0;
        static const unsigned sregs[3] = {0, 2, 3};
        mov_imm(r, 0x2b);
        if (chance(20)) b(0x66);
        b(0x8e), b(0xc0 | sregs[below(3)] << 3 | (unsigned)r);
        return 1;
    }
    case 2: { // PUSH Sreg, POP r
        int r = free_reg(0);
        if (r < 0) return 0;
        static const uint8_t push[6][2] = {{0x06}, {0x0e}, {0x16}, {0x1e}, {0x0f, 0xa0}, {0x0f, 0xa8}};
        unsigned s = below(6);
        b(push[s][0]);
        if (push[s][1]) b(push[s][1]);
        b(0x58u + (unsigned)r);
        // The push writes 16 bits of the slot: its upper half is what lay below ESP, which is
        // not the program's.
        b(0x0f), b(0xb7), b(0xc0 | (unsigned)r << 3 | (unsigned)r);
        return 1;
    }
    case 3: { // PUSH ES/SS/DS, POP ES/SS/DS
        static const uint8_t push[3] = {0x06, 0x16, 0x1e}, pop[3] = {0x07, 0x17, 0x1f};
        b(push[below(3)]);
        b(pop[below(3)]);
        return 1;
    }
    case 4: { // LDS, LES, LSS: an offset and the user data selector
        int r = free_reg(0);
        if (r < 0) return 0;
        uint32_t addr = DATA_BASE + 0x1000u + below(0xd000u);
        b(0xc7), b(0x05), d32(addr), d32(rnd());
        b(0x66), b(0xc7), b(0x05), d32(addr + 4), w16(0x2b);
        unsigned k = below(3);
        if (k == 2) b(0x0f), b(0xb2);
        else b(k ? 0xc4 : 0xc5);
        b(0x05 | (unsigned)r << 3), d32(addr);
        return 1;
    }
    default: { // MOV r, FS / GS
        int r = free_reg(0);
        if (r < 0) return 0;
        b(0x8c), b(0xc0 | (4 + below(2)) << 3 | (unsigned)r);
        return 1;
    }
    }
}

// x87.
static int u_x87(void) {
    unsigned k = below(10);
    if (k <= 2) { // memory operands
        static const struct { uint8_t op, ext, size, store; } forms[] = {
            {0xd9, 0, 4, 0},  {0xdd, 0, 8, 0},  {0xdb, 0, 4, 0},  {0xdf, 0, 2, 0}, {0xdf, 5, 8, 0}, {0xdb, 5, 10, 0},
            {0xdf, 4, 10, 0}, {0xd9, 2, 4, 1},  {0xd9, 3, 4, 1},  {0xdd, 2, 8, 1}, {0xdd, 3, 8, 1}, {0xdb, 2, 4, 1},
            {0xdb, 3, 4, 1},  {0xdf, 2, 2, 1},  {0xdf, 3, 2, 1},  {0xdf, 7, 8, 1}, {0xdb, 7, 10, 1}, {0xdf, 6, 10, 1},
            {0xdb, 1, 4, 1},  {0xdd, 1, 8, 1},  {0xd8, 0, 4, 0},  {0xd8, 1, 4, 0}, {0xd8, 2, 4, 0}, {0xd8, 3, 4, 0},
            {0xd8, 4, 4, 0},  {0xd8, 5, 4, 0},  {0xd8, 6, 4, 0},  {0xd8, 7, 4, 0}, {0xdc, 0, 8, 0}, {0xdc, 1, 8, 0},
            {0xdc, 4, 8, 0},  {0xdc, 6, 8, 0},  {0xda, 0, 4, 0},  {0xda, 1, 4, 0}, {0xda, 6, 4, 0}, {0xde, 0, 2, 0},
            {0xde, 7, 2, 0},  {0xd9, 7, 2, 1},  {0xdd, 7, 2, 1},
        };
        unsigned f = below(sizeof forms / sizeof forms[0]);
        Mem m;
        make_mem(&m, forms[f].size, 1, forms[f].store, 1, 0);
        if (chance(10)) seg_prefix_for(forms[f].store);
        b(forms[f].op);
        put_mem(&m, forms[f].ext);
        return 1;
    }
    if (k == 3) { // FLDCW: a precision and a rounding, exceptions masked
        Mem m;
        make_mem(&m, 2, 1, 1, 1, 0);
        b(0x66), b(0xc7), put_mem(&m, 0), w16(0x037fu | below(4) << 8 | below(4) << 10);
        b(0xd9), put_mem(&m, 5);
        return 1;
    }
    if (k == 4) { // FNSTSW AX
        if (!is_free(EAX)) return 0;
        b(0xdf), b(0xe0);
        return 1;
    }
    if (k == 5) { // D9 E0..FF, the defined ones
        static const uint8_t ops[] = {0xe0, 0xe1, 0xe4, 0xe5, 0xe8, 0xe9, 0xea, 0xeb, 0xec, 0xed, 0xee, 0xf0, 0xf1,
                                      0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff};
        uint8_t op = ops[below(sizeof ops)];
        int transcendental = (op >= 0xf0 && op <= 0xf3) || op == 0xf9 || op == 0xfb || op >= 0xfe;
        if (opt_defined && transcendental) return 0;
        b(0xd9), b(op);
        return 1;
    }
    // Register forms: arithmetic, exchanges, compares into EFLAGS, conditional moves.
    static const uint8_t forms[][2] = {{0xd8, 0xc0}, {0xd8, 0xc8}, {0xd8, 0xd0}, {0xd8, 0xe0}, {0xd8, 0xf0},
                                       {0xdc, 0xc0}, {0xdc, 0xe8}, {0xdc, 0xf8}, {0xde, 0xc0}, {0xde, 0xc8},
                                       {0xde, 0xe0}, {0xde, 0xf8}, {0xd9, 0xc0}, {0xd9, 0xc8}, {0xdd, 0xd8},
                                       {0xdd, 0xc0}, {0xdb, 0xf0}, {0xdb, 0xe8}, {0xdf, 0xf0}, {0xdf, 0xe8},
                                       {0xda, 0xc0}, {0xda, 0xc8}, {0xda, 0xd0}, {0xda, 0xd8}, {0xdb, 0xc0},
                                       {0xdb, 0xc8}, {0xdb, 0xd0}, {0xdb, 0xd8}, {0xdd, 0xe0}, {0xdd, 0xe8}};
    unsigned f = below(sizeof forms / sizeof forms[0]);
    b(forms[f][0]), b(forms[f][1] + below(8));
    if (chance(5)) b(0xdb), b(chance(50) ? 0xe2 : 0xe3); // FNCLEX, FNINIT
    return 1;
}

// x87 and SSE state in memory: FNSTENV, FLDENV, FNSAVE, FRSTOR, FXSAVE, FXRSTOR. The images hold
// the last x87 instruction's address (FIP), which is the guest's own on Linux.
static uint32_t image_address(unsigned size, unsigned align) {
    return (DATA_BASE + 0x1000u + below(0xe000u - size)) & ~(align - 1);
}
static int u_fpenv(void) {
    uint32_t addr;
    switch (below(3)) {
    case 0:
        addr = image_address(28, 4);
        b(0xd9), b(0x35), d32(addr); // FNSTENV
        if (chance(50)) b(0xd9), b(0x25), d32(addr); // FLDENV
        return 1;
    case 1:
        addr = image_address(108, 4);
        b(0xdd), b(0x35), d32(addr); // FNSAVE
        if (chance(50)) b(0xdd), b(0x25), d32(addr); // FRSTOR
        return 1;
    default:
        addr = image_address(512, 16);
        b(0x0f), b(0xae), b(0x05), d32(addr); // FXSAVE
        if (chance(50)) b(0x0f), b(0xae), b(0x0d), d32(addr); // FXRSTOR
        return 1;
    }
}

// XSAVE, XSAVEOPT, XSAVEC and XRSTOR, of a random choice of the components the generator's ISA has
// (x87, SSE, AVX, AVX-512's opmask, ZMM_Hi256 and Hi16_ZMM).
static int u_xsave(void) {
    if (!is_free(EAX) || !is_free(EDX)) return 0;
    uint32_t all = isa == 2 ? 0xe7u : isa == 1 ? 7u : 3u;
    uint32_t addr = image_address(4096, 64);
    // XSAVE writes only the bits of XSTATE_BV it was asked for; XRSTOR wants the rest of the header 0.
    for (unsigned i = 0; i < 16; ++i) b(0xc7), b(0x05), d32(addr + 512 + i * 4), d32(0);
    mov_imm(EAX, chance(30) ? all : rnd() & all), mov_imm(EDX, 0);
    unsigned kind = below(3);
    if (kind == 2) b(0x0f), b(0xc7), b(0x25), d32(addr); // XSAVEC
    else b(0x0f), b(0xae), b(kind ? 0x35 : 0x25), d32(addr); // XSAVEOPT, XSAVE
    if (chance(60)) {
        if (chance(30)) mov_imm(EAX, rnd() & all);
        b(0x0f), b(0xae), b(0x2d), d32(addr); // XRSTOR
    }
    return 1;
}

// SSE and MMX.
typedef enum { XX, XS, XG, GX, GXRM, GG, GRP, MMX, MMXS } SseKind;
typedef struct {
    uint8_t pfx, map, op, kind, msize, align, imm, flags;
} SseOp;
enum { MEMONLY = 1, REGONLY = 2, WRITES_ECX = 4, UNALIGNED = 8 }; // m128 is aligned unless UNALIGNED
static const SseOp sse_ops[] = {
    {0x66, 1, 0xfe, XX, 16, 0, 0, 0},       {0x66, 1, 0xef, XX, 16, 0, 0, 0},  {0x66, 1, 0xfa, XX, 16, 0, 0, 0},
    {0x66, 1, 0xf4, XX, 16, 0, 0, 0},       {0x66, 1, 0xd5, XX, 16, 0, 0, 0},  {0x66, 2, 0x40, XX, 16, 0, 0, 0},
    {0, 1, 0x58, XX, 16, 0, 0, 0},          {0, 1, 0x59, XX, 16, 0, 0, 0},     {0, 1, 0x5e, XX, 16, 0, 0, 0},
    {0x66, 1, 0x58, XX, 16, 0, 0, 0},       {0xf2, 1, 0x58, XX, 8, 0, 0, 0},   {0xf3, 1, 0x5c, XX, 4, 0, 0, 0},
    {0xf2, 1, 0x51, XX, 8, 0, 0, 0},        {0, 1, 0x5d, XX, 16, 0, 0, 0},     {0, 1, 0xc2, XX, 16, 0, 8, 0},
    {0x66, 1, 0x70, XX, 16, 0, 1, 0},       {0xf2, 1, 0x70, XX, 16, 0, 1, 0},  {0x66, 2, 0x00, XX, 16, 0, 0, 0},
    {0x66, 3, 0x0f, XX, 16, 0, 1, 0},       {0x66, 1, 0x62, XX, 16, 0, 0, 0},  {0x66, 1, 0x6c, XX, 16, 0, 0, 0},
    {0, 1, 0xc6, XX, 16, 0, 1, 0},          {0x66, 1, 0x74, XX, 16, 0, 0, 0},  {0x66, 1, 0x64, XX, 16, 0, 0, 0},
    {0x66, 2, 0x37, XX, 16, 0, 0, 0},       {0x66, 1, 0xda, XX, 16, 0, 0, 0},  {0x66, 2, 0x3d, XX, 16, 0, 0, 0},
    {0x66, 1, 0xe0, XX, 16, 0, 0, 0},       {0x66, 1, 0xf6, XX, 16, 0, 0, 0},  {0x66, 1, 0xd2, XX, 16, 0, 0, 0},
    {0, 1, 0x5a, XX, 8, 0, 0, 0},           {0x66, 1, 0x5b, XX, 16, 0, 0, 0},  {0xf3, 1, 0xe6, XX, 8, 0, 0, 0},
    {0, 1, 0x2e, XX, 4, 0, 0, 0},           {0x66, 1, 0x2f, XX, 8, 0, 0, 0},   {0, 1, 0x54, XX, 16, 0, 0, 0},
    {0, 1, 0x14, XX, 16, 0, 0, 0},          {0x66, 3, 0x0b, XX, 8, 0, 16, 0},  {0x66, 3, 0x40, XX, 16, 0, 1, 0},
    {0x66, 2, 0x17, XX, 16, 0, 0, 0},       {0x66, 3, 0x44, XX, 16, 0, 1, 0},  {0x66, 2, 0xdc, XX, 16, 0, 0, 0},
    {0x66, 2, 0xdd, XX, 16, 0, 0, 0},       {0, 2, 0xc8, XX, 16, 0, 0, 0},     {0x66, 2, 0x2b, XX, 16, 0, 0, 0},
    {0x66, 1, 0x6b, XX, 16, 0, 0, 0},       {0x66, 2, 0x20, XX, 8, 0, 0, 0},   {0x66, 3, 0x0e, XX, 16, 0, 1, 0},
    {0x66, 2, 0x10, XX, 16, 0, 0, 0},       {0x66, 2, 0x15, XX, 16, 0, 0, 0},  {0x66, 3, 0x63, XX, 16, 0, 1, WRITES_ECX},
    {0, 1, 0x28, XX, 16, 16, 0, 0},         {0, 1, 0x10, XX, 16, 0, 0, UNALIGNED},     {0x66, 1, 0x6f, XX, 16, 16, 0, 0},
    {0xf3, 1, 0x6f, XX, 16, 0, 0, UNALIGNED},       {0xf3, 1, 0x7e, XX, 8, 0, 0, 0},   {0xf2, 1, 0x10, XX, 8, 0, 0, 0},
    {0, 1, 0x12, XX, 8, 0, 0, 0},           {0, 1, 0x16, XX, 8, 0, 0, 0},      {0x66, 2, 0x2a, XX, 16, 16, 0, MEMONLY},
    {0, 1, 0x29, XS, 16, 16, 0, 0},         {0, 1, 0x11, XS, 16, 0, 0, UNALIGNED},     {0x66, 1, 0x7f, XS, 16, 16, 0, 0},
    {0xf3, 1, 0x7f, XS, 16, 0, 0, UNALIGNED},       {0x66, 1, 0xd6, XS, 8, 0, 0, 0},   {0xf3, 1, 0x11, XS, 4, 0, 0, 0},
    {0x66, 1, 0xe7, XS, 16, 16, 0, MEMONLY}, {0, 1, 0x2b, XS, 16, 16, 0, MEMONLY}, {0x66, 1, 0x6e, XG, 4, 0, 0, 0},
    {0x66, 3, 0x22, XG, 4, 0, 4, 0},        {0x66, 3, 0x20, XG, 1, 0, 16, 0},  {0xf2, 1, 0x2a, XG, 4, 0, 0, 0},
    {0xf3, 1, 0x2a, XG, 4, 0, 0, 0},        {0x66, 1, 0xc4, XG, 2, 0, 8, 0},   {0x66, 1, 0xc5, GX, 16, 0, 8, REGONLY},
    {0x66, 1, 0xd7, GX, 16, 0, 0, REGONLY}, {0, 1, 0x50, GX, 16, 0, 0, REGONLY}, {0xf2, 1, 0x2d, GX, 8, 0, 0, 0},
    {0xf2, 1, 0x2c, GX, 8, 0, 0, 0},        {0xf3, 1, 0x2d, GX, 4, 0, 0, 0},   {0x66, 1, 0x7e, GXRM, 4, 0, 0, 0},
    {0x66, 3, 0x16, GXRM, 4, 0, 4, 0},      {0x66, 3, 0x14, GXRM, 1, 0, 16, 0}, {0xf2, 2, 0xf1, GG, 4, 0, 0, 0},
    {0xf2, 2, 0xf0, GG, 1, 0, 0, 0},        {0, 2, 0xf0, GG, 4, 0, 0, MEMONLY}, {0x66, 1, 0x72, GRP, 6, 0, 33, 0},
    {0x66, 1, 0x73, GRP, 3, 0, 17, 0},      {0x66, 1, 0x73, GRP, 7, 0, 17, 0}, {0, 1, 0xfe, MMX, 8, 0, 0, 0},
    {0, 1, 0x6f, MMX, 8, 0, 0, 0},          {0, 2, 0x00, MMX, 8, 0, 0, 0},     {0, 1, 0xf5, MMX, 8, 0, 0, 0},
    {0, 1, 0x7f, MMXS, 8, 0, 0, 0},         {0, 1, 0x6e, MMX, 4, 0, 0, 0x80},  {0, 1, 0x7e, MMXS, 4, 0, 0, 0x80},
};
static int u_sse(void) {
    if (chance(4)) { // LDMXCSR of a rounding mode and flush-to-zero, exceptions masked; STMXCSR
        Mem m;
        make_mem(&m, 4, 4, 1, 1, 0);
        b(0xc7), put_mem(&m, 0), d32(0x1f80u | below(4) << 13 | (chance(20) ? 0x8040u : 0) | below(64));
        b(0x0f), b(0xae), put_mem(&m, 2);
        if (chance(50)) b(0x0f), b(0xae), put_mem(&m, 3);
        return 1;
    }
    if (chance(3)) {
        b(0x0f), b(0x77); // EMMS
        return 1;
    }
    const SseOp *o = &sse_ops[below(sizeof sse_ops / sizeof sse_ops[0])];
    if ((o->flags & WRITES_ECX) && !is_free(ECX)) return 0;
    if (opt_defined && o->map == 2 && o->op == 0xc8) return 0; // SHA1NEXTE
    int gpr = -1;
    RM x;
    unsigned reg = below(8);
    int mem = (o->flags & MEMONLY) || (!(o->flags & REGONLY) && chance(50));
    unsigned align = o->align;
    if (o->msize == 16 && !(o->flags & UNALIGNED)) align = 16;
    if (align && on(CAT_FAULT) && chance(3)) align |= MISALIGN;
    switch (o->kind) {
    case XX: case XS: case GRP: case MMX: case MMXS: case GX:
        if (o->kind == GX) {
            gpr = free_reg(0);
            if (gpr < 0) return 0;
            reg = (unsigned)gpr;
        }
        if (o->kind == GRP) mem = 0, reg = o->msize;
        if (o->flags & 0x80) { // MOVD with an MMX register: the r/m is a GPR or memory
            if (o->kind == MMXS) make_rm(&x, 4, 1, 0);
            else make_rm(&x, 4, 0, 0);
            break;
        }
        if (mem) x.mem = 1, make_mem(&x.m, o->kind == GRP ? 16 : o->msize, align ? align : 1,
                                     o->kind == XS || o->kind == MMXS, 1, 0);
        else x.mem = 0, x.reg = (int)below(8);
        break;
    case XG: make_rm(&x, o->msize, 0, 0); break;
    case GXRM: make_rm(&x, o->msize == 1 ? 4 : o->msize, 1, 0); break;
    case GG:
        gpr = free_reg(0);
        if (gpr < 0) return 0;
        reg = (unsigned)gpr;
        if (o->flags & MEMONLY) x.mem = 1, make_mem(&x.m, o->msize, 1, 0, 1, 0);
        else make_rm(&x, o->msize, 0, 0);
        break;
    }
    if (x.mem && chance(8)) seg_prefix_for(o->kind == XS || o->kind == GXRM || o->kind == MMXS);
    if (o->pfx) b(o->pfx);
    b(0x0f);
    if (o->map == 2) b(0x38);
    else if (o->map == 3) b(0x3a);
    b(o->op);
    put_rm(&x, reg);
    if (o->imm) b(o->imm == 1 ? rnd() : below(o->imm));
    return 1;
}

// VEX: in 32-bit code, C4 and C5 are VEX only when the next byte's top two bits are 11 (else LES,
// LDS), so R and X are 1; B and the top bit of vvvv are ignored there, and so is W for the general
// register instructions: the generator sets them at random.
static void vex(unsigned map, unsigned pp, unsigned l, unsigned w, unsigned vvvv) {
    if (map == 1 && !w && chance(60)) {
        b(0xc5), b(0x80 | (~vvvv & 7u) << 3 | 0x40 | l << 2 | pp);
    } else {
        b(0xc4), b(0xc0 | (chance(50) ? 0x20u : 0u) | map);
        b(w << 7 | (~vvvv & 7u) << 3 | (on(CAT_VVVV) && chance(30) ? 0u : 0x40u) | l << 2 | pp);
    }
}
static int u_avx(void) {
    unsigned k = below(14);
    if (k <= 5) { // vector: dest, vvvv, r/m
        static const struct { uint8_t pp, map, op, w, lmask, imm; } ops[] = {
            {1, 1, 0xfe, 0, 3, 0}, {1, 1, 0xef, 0, 3, 0}, {0, 1, 0x58, 0, 3, 0}, {1, 1, 0x59, 0, 3, 0},
            {1, 2, 0xb8, 0, 3, 0}, {1, 2, 0x99, 1, 1, 0}, {1, 2, 0x36, 0, 2, 0}, {1, 2, 0x00, 0, 3, 0},
            {1, 3, 0x02, 0, 3, 1}, {1, 3, 0x46, 0, 2, 1}, {1, 3, 0x38, 0, 2, 2}, {1, 1, 0xd4, 0, 3, 0},
            {1, 2, 0x47, 0, 3, 0}, {1, 1, 0x74, 0, 3, 0}, {0, 1, 0xc6, 0, 3, 1}, {1, 1, 0x7c, 0, 3, 0},
        };
        unsigned i = below(sizeof ops / sizeof ops[0]);
        unsigned l = ops[i].lmask == 3 ? below(2) : ops[i].lmask - 1;
        RM x;
        if (chance(50)) x.mem = 1, make_mem(&x.m, l ? 32 : 16, 1, 0, 1, 0);
        else x.mem = 0, x.reg = (int)below(8);
        if (x.mem && chance(8)) seg_prefix();
        vex(ops[i].map, ops[i].pp, l, ops[i].w, below(8));
        b(ops[i].op), put_rm(&x, below(8));
        if (ops[i].imm == 1) b(rnd());
        else if (ops[i].imm == 2) b(below(2));
        return 1;
    }
    if (k == 6) { // loads and stores: VMOVDQU, VMOVAPS, VEXTRACTI128, VPBROADCASTD, VPMASKMOVD
        unsigned l = below(2), v = below(5);
        RM x;
        x.mem = 1;
        if (v == 4) { // masked: lanes past the end of the data window are not touched
            make_mem(&x.m, 32, 4, 1, 1, 0);
        } else make_mem(&x.m, l ? 32 : 16, v == 1 ? (l ? 32 : 16) : 1, v == 2 || (v == 0 && chance(50)), 1, 0);
        if (v == 0) vex(1, 2, l, 0, 0), b(chance(50) ? 0x6f : 0x7f);
        else if (v == 1) vex(1, 0, l, 0, 0), b(chance(50) ? 0x28 : 0x29);
        else if (v == 2) vex(3, 1, 1, 0, 0), b(0x39);
        else if (v == 3) vex(2, 1, l, 0, 0), b(0x58);
        else vex(2, 1, l, 0, below(8)), b(chance(50) ? 0x8c : 0x8e);
        put_rm(&x, below(8));
        if (v == 2) b(below(2));
        return 1;
    }
    if (k == 7) { // VZEROUPPER, VZEROALL: in 32-bit code, of ymm0..7 only
        vex(1, 0, below(2), 0, 0), b(0x77);
        return 1;
    }
    if (k == 8) { // VPGATHERDD with VSIB: indices masked into the data window
        unsigned d = below(8), i = (d + 1 + below(7)) % 8, m = i, l = below(2);
        while (m == d || m == i) m = (m + 1) % 8;
        int base = free_reg(BIT(EBP)); // SIB base 101 with mod 00 is no base
        if (base < 0) return 0;
        vex(1, 1, l, 0, i), b(0xdb), b(0x05 | i << 3), d32(INIT_BASE + INIT_MASK); // vpand
        if (chance(70)) vex(1, 1, l, 0, m), b(0x76), b(0xc0 | m << 3 | m);        // vpcmpeqd: all lanes
        mov_imm(base, DATA_BASE + 0x1000u + below(0x8000u));
        vex(2, 1, l, 0, m), b(0x90);
        b(0x04 | d << 3), b(below(4) << 6 | i << 3 | (unsigned)base);
        return 1;
    }
    if (k == 9) { // VMOVD, VPINSRD, VPEXTRD, VCVTSI2SD: W is ignored in 32-bit code
        unsigned v = below(4), w = chance(50);
        RM x;
        make_rm(&x, 4, v == 2, 0);
        if (v == 0) vex(1, 1, 0, w, 0), b(0x6e);
        else if (v == 1) vex(3, 1, 0, w, below(8)), b(0x22);
        else if (v == 2) vex(3, 1, 0, w, 0), b(0x16);
        else vex(1, 3, 0, w, below(8)), b(0x2a);
        put_rm(&x, below(8));
        if (v == 1 || v == 2) b(below(4));
        return 1;
    }
    // BMI1, BMI2: general registers; W is ignored in 32-bit code.
    int dest = free_reg(0);
    if (dest < 0) return 0;
    static const struct { uint8_t pp, map, op, form, ext; } ops[] = {
        {0, 2, 0xf2, 0, 0}, {0, 2, 0xf7, 1, 0}, {1, 2, 0xf7, 1, 0}, {2, 2, 0xf7, 1, 0}, {3, 2, 0xf7, 1, 0},
        {0, 2, 0xf5, 1, 0}, {3, 2, 0xf5, 0, 0}, {2, 2, 0xf5, 0, 0}, {3, 3, 0xf0, 2, 0}, {0, 2, 0xf3, 3, 3},
        {0, 2, 0xf3, 3, 1}, {0, 2, 0xf3, 3, 2}, {3, 2, 0xf6, 4, 0},
    };
    unsigned i = below(sizeof ops / sizeof ops[0]);
    if (ops[i].form == 4 && (!is_free(EDX) || dest == EDX)) return 0;
    int other = ops[i].form == 4 ? free_reg(BIT(dest) | BIT(EDX)) : -1;
    if (ops[i].form == 4 && other < 0) return 0;
    RM x;
    make_rm(&x, 4, 0, 0);
    unsigned w = chance(50);
    switch (ops[i].form) {
    case 0: vex(ops[i].map, ops[i].pp, 0, w, below(8)); b(ops[i].op); put_rm(&x, (unsigned)dest); break; // r, v, rm
    case 1: vex(ops[i].map, ops[i].pp, 0, w, below(8)); b(ops[i].op); put_rm(&x, (unsigned)dest); break; // r, rm, v
    case 2: vex(ops[i].map, ops[i].pp, 0, w, 0); b(ops[i].op); put_rm(&x, (unsigned)dest); b(rnd()); break;
    case 3: vex(ops[i].map, ops[i].pp, 0, w, (unsigned)dest); b(ops[i].op); put_rm(&x, ops[i].ext); break;
    default: vex(ops[i].map, ops[i].pp, 0, w, (unsigned)other); b(ops[i].op); put_rm(&x, (unsigned)dest); break;
    }
    return 1;
}

// EVEX: zmm0..7 and k0..7. P0's R, X, R' are 1 (32-bit code has no others), B is ignored; V' is 1.
static void evex(unsigned map, unsigned pp, unsigned w, unsigned vvvv, unsigned ll, unsigned bcst, unsigned z,
                 unsigned aaa) {
    b(0x62);
    b(0xd0 | (chance(50) ? 0x20u : 0u) | map);
    b(w << 7 | (~vvvv & 7u) << 3 | 0x40 | 0x04 | pp);
    b(z << 7 | ll << 5 | bcst << 4 | 0x08 | aaa);
}
static int u_avx512(void) {
    unsigned k = below(8), aaa = chance(60) ? below(8) : 0, z = aaa && chance(40);
    if (k <= 3) { // dest{k}{z}, vvvv, r/m: full vectors or a broadcast
        static const struct { uint8_t pp, map, op, imm; } ops[] = {
            {1, 1, 0xfe, 0}, {1, 3, 0x25, 1}, {1, 2, 0x7e, 0}, {1, 2, 0x50, 0}, {1, 2, 0x71, 0},
            {0, 1, 0x58, 0}, {1, 1, 0xef, 0}, {1, 2, 0x40, 0}, {0, 1, 0x59, 0},
        };
        unsigned i = below(sizeof ops / sizeof ops[0]), ll = below(3), bcst = chance(25);
        RM x;
        if (chance(50)) {
            unsigned bytes = bcst ? 4 : 16u << ll;
            x.mem = 1, make_mem(&x.m, bytes, 1, 0, bytes, 0);
        } else {
            x.mem = 0, x.reg = (int)below(8);
            if (bcst && i >= 5 && (i == 5 || i == 8)) ll = below(4); // rounding control, register form
            else bcst = 0;
        }
        evex(ops[i].map, ops[i].pp, 0, below(8), ll, bcst, z, aaa);
        b(ops[i].op), put_rm(&x, below(8));
        if (ops[i].imm) b(rnd());
        return 1;
    }
    if (k == 4) { // VMOVDQU32 load or store with a mask (a masked lane faults on nothing)
        unsigned ll = below(3), store = chance(50), bytes = 16u << ll;
        RM x;
        x.mem = 1;
        make_mem(&x.m, bytes, 1, store, bytes, 0);
        evex(1, 2, 0, 0, ll, 0, store ? 0 : z, aaa);
        b(store ? 0x7f : 0x6f), put_rm(&x, below(8));
        return 1;
    }
    if (k == 5) { // VPCOMPRESSD to memory: disp8 scales by the element size
        unsigned ll = below(3);
        RM x;
        x.mem = 1;
        make_mem(&x.m, 16u << ll, 1, 1, 4, 0);
        evex(2, 1, 0, 0, ll, 0, 0, aaa);
        b(0x8b), put_rm(&x, below(8));
        return 1;
    }
    if (k == 6) { // VPCMPD k, zmm, zmm/m, imm; KMOVW, KANDW, KORTESTW
        unsigned v = below(4);
        if (v == 0) {
            unsigned ll = below(3);
            RM x;
            if (chance(50)) x.mem = 1, make_mem(&x.m, 16u << ll, 1, 0, 16u << ll, 0);
            else x.mem = 0, x.reg = (int)below(8);
            evex(3, 1, 0, below(8), ll, 0, 0, aaa);
            b(0x1f), put_rm(&x, below(8)), b(below(8));
        } else if (v == 1) {
            int r = free_reg(0);
            if (r < 0) return 0;
            if (chance(50)) vex(1, 0, 0, 0, 0), b(0x92), b(0xc0 | below(8) << 3 | (unsigned)r); // KMOVW k, r32
            else vex(1, 0, 0, 0, 0), b(0x93), b(0xc0 | (unsigned)r << 3 | below(8));           // KMOVW r32, k
        } else if (v == 2) {
            vex(1, 0, 1, 0, below(8)), b(0x41), b(0xc0 | below(8) << 3 | below(8)); // KANDW
        } else {
            vex(1, 0, 0, 0, 0), b(0x98), b(0xc0 | below(8) << 3 | below(8)); // KORTESTW: flags
        }
        return 1;
    }
    // VPBROADCASTD zmm{k}, r32
    evex(2, 1, 0, 0, below(3), 0, z, aaa);
    b(0x7c), b(0xc0 | below(8) << 3 | below(8));
    return 1;
}

// Stack instructions (top level: ESP moves, and stays in the stack).
static int u_stack(void) {
    if (stack_depth > 0x3000 || stack_depth < -0x3000) return 0;
    switch (below(10)) {
    case 0: // PUSH r: 50+r, or FF /6 with a register operand, which JITs emit
        if (chance(30)) b(0xff), b(0xf0u | below(8));
        else b(0x50u + below(8));
        stack_depth += 4;
        return 1;
    case 1: { // POP r: 58+r, or 8F /0 with a register operand
        int r = free_reg(0);
        if (r < 0) return 0;
        if (chance(30)) b(0x8f), b(0xc0u | (unsigned)r);
        else b(0x58u + (unsigned)r);
        stack_depth -= 4;
        return 1;
    }
    case 2:
        if (chance(50)) b(0x6a), b(rnd());
        else b(0x68), d32(rnd());
        stack_depth += 4;
        return 1;
    case 3: { // PUSH r/m, POP r/m: their ESP-based addresses
        Mem m;
        int pop = chance(50);
        make_mem(&m, 4, 1, pop, 1, 0);
        if (chance(10)) seg_prefix_for(pop);
        b(pop ? 0x8f : 0xff), put_mem(&m, pop ? 0 : 6);
        stack_depth += pop ? -4 : 4;
        return 1;
    }
    case 4: // PUSH ESP, POP ESP, in either encoding
        if (chance(30)) b(0xff), b(0xf4);
        else b(0x54);
        if (chance(30)) b(0x8f), b(0xc4);
        else b(0x5c);
        return 1;
    case 5: b(0x54), stack_depth += 4; return 1;
    case 6: // PUSHAD, ..., POPAD
        b(0x60);
        simple_units((int)below(3));
        b(0x61);
        return 1;
    case 7: { // PUSHFD, change the arithmetic flags and DF, POPFD
        static const uint32_t bits[] = {0x1, 0x4, 0x10, 0x40, 0x80, 0x400, 0x800};
        b(0x9c);
        if (chance(80)) b(0x81), b(0x34), b(0x24), d32(bits[below(7)] | (chance(50) ? bits[below(7)] : 0));
        b(0x9d);
        return 1;
    }
    case 8: // ENTER and LEAVE
        if (!is_free(EBP)) return 0;
        {
            unsigned level = chance(70) ? below(3) : chance(80) ? below(8) : rnd() & 0xff;
            if ((level & 31) >= 2) {
                if (chance(50)) b(0x89), b(0xe5); // mov ebp, esp
                else mov_imm(EBP, DATA_BASE + 0x4000u + below(0x8000u));
            }
            b(0xc8), w16(chance(80) ? below(64) * 4 : below(600)), b(level);
            R |= BIT(EBP);
            simple_units((int)below(3));
            R &= ~BIT(EBP);
            b(0xc9);
        }
        return 1;
    default: // PUSHAD alone, or POPAD alone at the top level
        if (chance(50)) b(0x60), stack_depth += 32;
        else if (R == 0) b(0x61), stack_depth -= 32;
        else return 0;
        return 1;
    }
}

// Operand-size prefixed stack instructions and near branches: 16-bit pushes and pops, POPFW,
// PUSHAW and POPAW, RET with 66 (to an IP of 16 bits).
static int u_o16stack(void) {
    if (stack_depth > 0x3000 || stack_depth < -0x3000) return 0;
    switch (below(6)) {
    case 0: {
        int r = free_reg(0);
        if (r < 0) return 0;
        b(0x66), b(0x50u + below(8)), b(0x66), b(0x58u + (unsigned)r);
        return 1;
    }
    case 1: b(0x66), b(0x6a), b(rnd()), stack_depth += 2; return 1;
    case 2: b(0x66), b(0x68), w16(rnd()), stack_depth += 2; return 1;
    case 3: b(0x66), b(0x9c), b(0x66), b(0x9d); return 1;
    case 4: b(0x66), b(0x60), b(0x66), b(0x61); return 1;
    default: { // PUSH r/m16, POP r/m16
        Mem m;
        make_mem(&m, 2, 1, 0, 1, 0);
        b(0x66), b(0xff), put_mem(&m, 6), stack_depth += 2;
        return 1;
    }
    }
}

// Branches.
static int u_jcc(void) {
    unsigned cc = below(16);
    int near = chance(25);
    uint8_t *at = P;
    if (near) b(0x0f), b(0x80 + cc), d32(0);
    else b(0x70 + cc), b(0);
    uint8_t *body = P;
    simple_units(1 + (int)below(3));
    uint32_t size = (uint32_t)(P - body);
    if (overflow) return 1;
    if (near) patch32(at + 2, size);
    else if (size <= 127) at[1] = (uint8_t)size;
    else { // too far for rel8: the near form (the body has no address of its own code)
        if (P + 4 > code_end) {
            overflow = 1;
            return 1;
        }
        memmove(at + 6, body, size);
        at[0] = 0x0f, at[1] = (uint8_t)(0x80 + cc);
        patch32(at + 2, size);
        P = at + 6 + size;
    }
    return 1;
}

static void junk(void) {
    for (unsigned n = below(12); n; --n) b(rnd());
}
static int u_jmp(void) {
    unsigned k = below(6);
    uint8_t *fix = NULL;
    if (k == 0) { // EB over bytes that never run
        b(0xeb);
        uint8_t *at = P;
        b(0);
        junk();
        *at = (uint8_t)(P - at - 1);
        return 1;
    }
    if (k == 1) {
        b(0xe9);
        uint8_t *at = P;
        d32(0);
        junk();
        patch32(at, (uint32_t)(P - at - 4));
        return 1;
    }
    if (k == 2) { // JMP r32
        int r = free_reg(0);
        if (r < 0) return 0;
        b(0xb8u + (unsigned)r), fix = P, d32(0);
        b(0xff), b(0xe0u + (unsigned)r);
    } else if (k == 3) { // JMP m32
        Mem m;
        make_mem(&m, 4, 1, 1, 1, 0);
        b(0xc7), put_mem(&m, 0), fix = P, d32(0);
        if (chance(10)) seg_prefix();
        b(0xff), put_mem(&m, 4);
    } else if (k == 4) { // PUSH, RET
        b(0x68), fix = P, d32(0);
        b(0xc3);
    } else { // a jump table: JMP [table + index * 4]
        int r = free_reg(0);
        if (r < 0) return 0;
        uint32_t table = (DATA_BASE + 0x1000u + below(0xc000u)) & ~3u, index = below(16);
        b(0xc7), b(0x05), d32(table + index * 4), fix = P, d32(0);
        mov_imm(r, index);
        b(0xff), b(0x24), b(0x85 | (unsigned)r << 3), d32(table);
    }
    junk();
    if (fix) patch32(fix, here());
    return 1;
}

static int u_loop(void) {
    if (!is_free(ECX)) return 0;
    unsigned v = below(5);
    if (v == 4) { // JECXZ over code
        mov_imm(ECX, below(2));
        b(0xe3);
        uint8_t *at = P;
        b(0);
        uint8_t *body = P;
        simple_units(1 + (int)below(2));
        if ((size_t)(P - body) > 127) return 0;
        *at = (uint8_t)(P - body);
        return 1;
    }
    mov_imm(ECX, 1 + below(4));
    uint8_t *top = P;
    R |= BIT(ECX);
    simple_units(1 + (int)below(3));
    R &= ~BIT(ECX);
    int32_t back = (int32_t)(top - (P + 2));
    if (v < 3 && back >= -128) {
        static const uint8_t ops[3] = {0xe2, 0xe1, 0xe0};
        b(ops[v]), b((uint8_t)back);
    } else { // DEC ECX, JNZ
        b(0x49);
        back = (int32_t)(top - (P + 2));
        if (back >= -128) b(0x75), b((uint8_t)back);
        else b(0x0f), b(0x85), d32((uint32_t)(top - (P + 4)));
    }
    return 1;
}

// A subroutine: CALL (rel32, r32, m32, a table), the body, RET or RET imm16 (with the arguments
// pushed before), then a jump past it.
static int u_call(void) {
    unsigned k = below(5), args = chance(30) ? below(4) : 0;
    if (k == 4) { // CALL to the next instruction, POP: the code's own address
        int r = free_reg(0);
        if (r < 0) return 0;
        b(0xe8), d32(0), b(0x58u + (unsigned)r);
        return 1;
    }
    for (unsigned i = 0; i < args; ++i) b(0x68), d32(rnd());
    uint8_t *fix = NULL;
    int rel = 0;
    if (k == 0) b(0xe8), fix = P, d32(0), rel = 1;
    else if (k == 1) {
        int r = free_reg(0);
        if (r < 0) return 0;
        b(0xb8u + (unsigned)r), fix = P, d32(0);
        b(0xff), b(0xd0u + (unsigned)r);
    } else if (k == 2) {
        Mem m;
        make_mem(&m, 4, 1, 1, 1, 0);
        b(0xc7), put_mem(&m, 0), fix = P, d32(0);
        b(0xff), put_mem(&m, 2);
    } else {
        int r = free_reg(0);
        if (r < 0) return 0;
        uint32_t table = (DATA_BASE + 0x1000u + below(0xc000u)) & ~3u, index = below(16);
        b(0xc7), b(0x05), d32(table + index * 4), fix = P, d32(0);
        mov_imm(r, index);
        b(0xff), b(0x14), b(0x85 | (unsigned)r << 3), d32(table);
    }
    b(0xe9);
    uint8_t *over = P;
    d32(0);
    if (overflow) return 1;
    if (rel) patch32(fix, (uint32_t)(P - (fix + 4)));
    else patch32(fix, here());
    simple_units((int)below(4));
    if (args) b(0xc2), w16(args * 4);
    else {
        int r = chance(15) ? free_reg(0) : -1;
        if (r < 0) b(0xc3);
        else b(0x58u + (unsigned)r), b(0xff), b(0xe0u + (unsigned)r); // POP r, JMP r
    }
    if (!overflow) patch32(over, (uint32_t)(P - (over + 4)));
    return 1;
}

// Far branches: within 32-bit code, into 64-bit code and back (Wine's thunks), IRET.
extern char fz_helper64[];
static int calls64; // the case calls 64-bit code (run_case)
static int u_far(void) {
    unsigned k = below(7);
    switch (k) {
    case 0: // JMP FAR 0x23:next
        b(0xea), d32(here() + 6), w16(0x23);
        return 1;
    case 1: { // CALL FAR 0x23:sub ... RETF
        unsigned args = chance(30) ? below(3) : 0;
        for (unsigned i = 0; i < args; ++i) b(0x6a), b(rnd());
        b(0x9a);
        uint8_t *fix = P;
        d32(0), w16(0x23);
        b(0xe9);
        uint8_t *over = P;
        d32(0);
        if (overflow) return 1;
        patch32(fix, here());
        simple_units((int)below(3));
        if (args) b(0xca), w16(args * 4);
        else b(0xcb);
        if (!overflow) patch32(over, (uint32_t)(P - (over + 4)));
        return 1;
    }
    case 2: case 3: { // CALL FAR 0x33:helper, directly or through an m16:32
        if (!is_free(EAX) || !is_free(EDX)) return 0;
        uint32_t helper = (uint32_t)(uintptr_t)fz_helper64;
        calls64 = 1;
        if (k == 2) b(0x9a), d32(helper), w16(0x33);
        else {
            uint32_t addr = DATA_BASE + 0x1000u + below(0xd000u);
            b(0xc7), b(0x05), d32(addr), d32(helper);
            b(0x66), b(0xc7), b(0x05), d32(addr + 4), w16(0x33);
            b(0xff), b(0x1d), d32(addr); // FF /3: CALL FAR m16:32
        }
        return 1;
    }
    case 4: { // JMP FAR m16:32 to 0x23:next
        uint32_t addr = DATA_BASE + 0x1000u + below(0xd000u);
        b(0xc7), b(0x05), d32(addr);
        uint8_t *fix = P;
        d32(0);
        b(0x66), b(0xc7), b(0x05), d32(addr + 4), w16(0x23);
        b(0xff), b(0x2d), d32(addr);
        junk();
        patch32(fix, here());
        return 1;
    }
    case 5: { // IRETD: EFLAGS (with some arithmetic flags changed), CS, EIP
        b(0x9c);
        if (chance(50)) b(0x81), b(0x34), b(0x24), d32(0x1u << (below(2) ? 0 : 6) | 0x800u * below(2));
        if (chance(50)) b(0x0e);
        else b(0x6a), b(0x23);
        b(0x68);
        uint8_t *fix = P;
        d32(0);
        b(0xcf);
        junk();
        patch32(fix, here());
        return 1;
    }
    default: { // PUSH 0x23, PUSH next, RETF
        b(0x6a), b(0x23), b(0x68);
        uint8_t *fix = P;
        d32(0);
        b(0xcb);
        junk();
        patch32(fix, here());
        return 1;
    }
    }
}

// Code that rewrites code: the next instruction, one further on, its opcode, a loop's own
// immediate, and code written and then called (a JIT's).
static uint8_t *slot;
static int u_smc(void) {
    int r = free_reg(0);
    if (r < 0) return 0;
    uint32_t at = here();
    switch (below(5)) {
    case 0: // the immediate of the next instruction
        if (chance(50)) b(0xc7), b(0x05), d32(at + 10 + 1), d32(rnd());
        else b(0xc6), b(0x05), d32(at + 7 + 1 + below(4)), b(rnd());
        b(0xb8u + (unsigned)r), d32(rnd());
        return 1;
    case 1: { // an instruction a few units on
        b(0xc7), b(0x05);
        uint8_t *fix = P;
        d32(0), d32(rnd());
        R |= BIT(r);
        simple_units(1 + (int)below(3));
        R &= ~BIT(r);
        patch32(fix, here() + 1);
        b(0xb8u + (unsigned)r), d32(rnd());
        return 1;
    }
    case 2: { // the next instruction's opcode: MOV r1 becomes MOV r2
        int r2 = free_reg(0);
        if (r2 < 0) return 0;
        b(0xc6), b(0x05), d32(at + 7), b(0xb8u + (unsigned)r2);
        b(0xb8u + (unsigned)r), d32(rnd());
        return 1;
    }
    case 3: { // a loop that increments the immediate of an instruction in its own body
        int acc = free_reg(BIT(r) | BIT(ECX));
        if (acc < 0 || !is_free(ECX) || r == ECX) return 0;
        mov_imm(ECX, 2 + below(4));
        uint8_t *top = P;
        b(0xb8u + (unsigned)r);
        uint32_t imm = here();
        d32(rnd());
        b(0x01), b(0xc0 | (unsigned)r << 3 | (unsigned)acc); // add acc, r
        b(0x81), b(0x05), d32(imm), d32(rnd());             // add dword [imm], x
        b(0xe2), b((uint8_t)(top - (P + 1)));
        return 1;
    }
    default: { // write MOV EAX, imm32; RET elsewhere, and call it
        if (!is_free(EAX)) return 0;
        uint32_t jit = (uint32_t)(uintptr_t)slot + CODE_JIT + below(0x100u) * 4u, v = rnd();
        b(0xc7), b(0x05), d32(jit), d32(0xb8u | v << 8);
        b(0xc7), b(0x05), d32(jit + 4), d32(v >> 24 | 0xc300u | (rnd() & 0xffff0000u));
        if (chance(50)) b(0xe8), d32(jit - (here() + 4));
        else b(0xb8u + (unsigned)r), d32(jit), b(0xff), b(0xd0u + (unsigned)r);
        return 1;
    }
    }
}

// Instructions that raise a signal: the case ends there, with the state at the fault.
static int u_fault(void) {
    int r = free_reg(0);
    if (r < 0) return 0;
    switch (below(16)) {
    case 0: b(0x0f), b(0x0b); return 1;           // UD2: SIGILL
    case 1: b(0xcc); return 1;                    // INT3: SIGTRAP
    case 2: b(0xcd), b(0x03); return 1;           // INT 3
    case 3: b(0xf4); return 1;                    // HLT: SIGSEGV
    case 4: b(0xfa); return 1;                    // CLI
    case 5: b(0xec); return 1;                    // IN AL, DX
    case 6: b(0xcd), b(0x81u + below(0x7e)); return 1; // INT n: SIGSEGV, error code n * 8 + 2
    case 7: // INTO with OF set or not
        if (!is_free(EAX)) return 0;
        mov_imm(EAX, chance(70) ? 0x7fffffffu : 1), b(0x83), b(0xc0), b(1), b(0xce);
        return 1;
    case 8: b(0x8b), b(0x05 | (unsigned)r << 3), d32(HOLE_BASE + below(4096)); return 1; // read: SEGV_MAPERR
    case 9: b(0x89), b(0x05 | below(8) << 3), d32(RO_BASE + below(4092)); return 1;    // write: SEGV_ACCERR
    case 10: // DIV by 0
        if (!is_free(EAX) || !is_free(EDX) || r == EAX || r == EDX) return 0;
        mov_imm(r, 0), b(0xf7), b(0xf0u + (unsigned)r);
        return 1;
    case 11: { // BOUND, in range or not: SIGSEGV
        uint32_t addr = DATA_BASE + 0x1000u + below(0xd000u);
        int32_t lo = (int32_t)rnd() >> 1, hi = lo + (int32_t)below(0x10000);
        b(0xc7), b(0x05), d32(addr), d32((uint32_t)lo);
        b(0xc7), b(0x05), d32(addr + 4), d32((uint32_t)hi);
        mov_imm(r, chance(50) ? (uint32_t)lo + below(0x10000) : rnd());
        b(0x62), b(0x05 | (unsigned)r << 3), d32(addr);
        return 1;
    }
    case 12: mov_imm(r, HOLE_BASE + below(4096)), b(0xff), b(0xd0u + (unsigned)r); return 1; // call into a hole
    case 13: b(0xf0), b(0x01), b(0xc0 | below(64)); return 1;                              // LOCK on a register: SIGILL
    case 14: b(0xea), d32(here() + 6), w16(chance(50) ? 0x2b : 0); return 1;               // JMP FAR to a data selector
    default: { // MOVAPS from an address that is not aligned
        Mem m;
        make_mem(&m, 16, 16 | MISALIGN, 0, 1, 0);
        b(0x0f), b(0x28), put_mem(&m, below(8));
        return 1;
    }
    }
}

// INT 0x80 from 32-bit code in a 64-bit process: Linux's i386 system call table.
static int u_int80(void) {
    if (!is_free(EAX) || !is_free(EBX) || !is_free(ECX) || !is_free(EDX)) return 0;
    static const uint32_t calls[][2] = {{9999, 0}, {199, 0}, {200, 0}, {4, (uint32_t)-1}, {54, (uint32_t)-1},
                                        {201, 0}, {202, 0}, {6, (uint32_t)-1}};
    unsigned i = below(sizeof calls / sizeof calls[0]);
    mov_imm(EAX, calls[i][0]), mov_imm(EBX, calls[i][1]), mov_imm(ECX, 0), mov_imm(EDX, 0);
    b(0xcd), b(0x80);
    return 1;
}

// TF: a single-step trap after the instruction that follows the POPFD that sets it.
static int u_tf(void) {
    b(0x9c), b(0x81), b(0x0c), b(0x24), d32(0x100), b(0x9d);
    b(0x90);
    return 1;
}

typedef struct {
    int (*fn)(void);
    unsigned weight;
    int cat;
    Kind kind;
} Unit;
static const Unit units[] = {
    {u_alu, 40, CAT_GPR, SIMPLE},        {u_incdec, 8, CAT_GPR, SIMPLE},   {u_mov, 30, CAT_GPR, SIMPLE},
    {u_test_xchg, 10, CAT_GPR, SIMPLE},  {u_shift, 16, CAT_GPR, SIMPLE},   {u_shxd, 6, CAT_GPR, SIMPLE},
    {u_bt, 8, CAT_GPR, SIMPLE},          {u_muldiv, 12, CAT_GPR, SIMPLE},  {u_imul, 6, CAT_GPR, SIMPLE},
    {u_movx, 6, CAT_GPR, SIMPLE},        {u_bits, 8, CAT_GPR, SIMPLE},     {u_cond, 10, CAT_GPR, SIMPLE},
    {u_atomic, 8, CAT_GPR, SIMPLE},      {u_flags, 8, CAT_GPR, SIMPLE},    {u_bcd, 6, CAT_BCD, SIMPLE},
    {u_xlat, 2, CAT_GPR, SIMPLE},        {u_string, 10, CAT_STRING, SIMPLE}, {u_seg, 6, CAT_SEG, SIMPLE},
    {u_x87, 14, CAT_X87, SIMPLE},        {u_fpenv, 2, CAT_FPENV, SIMPLE},  {u_xsave, 2, CAT_XSAVE, SIMPLE},
    {u_sse, 20, CAT_SSE, SIMPLE},        {u_avx, 16, CAT_AVX, SIMPLE},     {u_avx512, 14, CAT_AVX512, SIMPLE},
    {u_stack, 14, CAT_STACK, STACK},     {u_o16stack, 4, CAT_O16STACK, STACK},
    {u_addr16, 3, CAT_ADDR16, STACK},    {u_jcc, 14, CAT_CONTROL, CONTROL},
    {u_jmp, 6, CAT_CONTROL, CONTROL},    {u_loop, 6, CAT_CONTROL, CONTROL}, {u_call, 8, CAT_CONTROL, CONTROL},
    {u_far, 6, CAT_FAR, CONTROL},        {u_smc, 4, CAT_SMC, CONTROL},     {u_fault, 2, CAT_FAULT, CONTROL},
    {u_int80, 1, CAT_INT80, CONTROL},    {u_tf, 1, CAT_TF, CONTROL}, // a case ends at a fault
};
#define UNIT_COUNT (sizeof units / sizeof units[0])

static int usable(const Unit *u, int simple) {
    if (!on(u->cat) || (simple && u->kind != SIMPLE)) return 0;
    if (u->cat == CAT_AVX && isa < 1) return 0;
    if (u->cat == CAT_AVX512 && isa < 2) return 0;
    return 1;
}
static void unit(int simple) {
    unsigned total = 0;
    for (size_t i = 0; i < UNIT_COUNT; ++i)
        if (usable(&units[i], simple)) total += units[i].weight;
    if (!total) return;
    for (int tries = 0; tries < 20; ++tries) {
        unsigned pick = below(total);
        size_t i = 0;
        for (;; ++i) {
            if (!usable(&units[i], simple)) continue;
            if (pick < units[i].weight) break;
            pick -= units[i].weight;
        }
        uint8_t *start = P;
        unsigned saved_r = R;
        int depth = stack_depth;
        if (units[i].fn()) {
            if (opt_defined) b(0x3c), b(0x5a); // CMP AL, 5Ah
            return;
        }
        P = start, R = saved_r, stack_depth = depth, overflow = 0;
    }
}
static void simple_units(int n) {
    ++nest;
    while (n-- > 0 && !overflow) unit(1);
    --nest;
}

// ---------------------------------------------------------------------------------------------
// A case.

#define OUT(off) (OUT_BASE + (off))
static void prologue(void) {
    b(0xbc), d32(STACK_START); // mov esp
    for (unsigned i = 0; i < 8; ++i) {
        if (isa == 2) { // vmovdqu64 zmm, [INIT]
            b(0x62), b(0xf1), b(0xfe), b(0x48), b(0x6f), b(0x05 | i << 3), d32(INIT_BASE + INIT_VEC + i * 64);
        } else if (isa == 1) { // vmovdqu ymm, [INIT]
            b(0xc5), b(0xfe), b(0x6f), b(0x05 | i << 3), d32(INIT_BASE + INIT_VEC + i * 64);
        } else { // movdqu xmm, [INIT]
            b(0xf3), b(0x0f), b(0x6f), b(0x05 | i << 3), d32(INIT_BASE + INIT_VEC + i * 64);
        }
    }
    if (isa == 2)
        for (unsigned i = 0; i < 8; ++i) b(0xc4), b(0xe1), b(0xf8), b(0x90), b(0x05 | i << 3), d32(INIT_BASE + INIT_K + i * 8);
    b(0xdb), b(0xe3); // fninit
    for (unsigned i = 0; i < 3; ++i) b(0xdb), b(0x05), d32(INIT_BASE + INIT_VEC + i * 4); // fild
    static const uint32_t flag_bits[] = {0x1, 0x4, 0x10, 0x40, 0x80, 0x800, 0x400};
    uint32_t flags = 0x2;
    for (unsigned i = 0; i < 7; ++i)
        if (chance(i == 6 ? 10 : 50)) flags |= flag_bits[i];
    b(0x68), d32(flags), b(0x9d); // push, popfd
    for (int r = 0; r < 8; ++r) {
        if (r == ESP) continue;
        uint32_t v = chance(30) ? DATA_BASE + 0x1000u + below(0xd000u) : chance(30) ? below(64) : rnd();
        mov_imm(r, v);
    }
}
static void epilogue(void) {
    b(0x9c), b(0x8f), b(0x05), d32(OUT(OUT_FLAGS)); // pushfd, pop [flags]
    b(0xa3), d32(OUT(OUT_GPR));                     // eax
    for (unsigned r = 1; r < 8; ++r) b(0x89), b(0x05 | r << 3), d32(OUT(OUT_GPR) + r * 4);
    for (unsigned s = 0; s < 6; ++s) b(0x8c), b(0x05 | s << 3), d32(OUT(OUT_SEG) + s * 2);
    // Not FXSAVE, whose image the cases compare (u_fpenv): the vector registers one by one, MXCSR,
    // and the x87 state with FNSAVE.
    for (unsigned i = 0; i < 8; ++i) {
        if (isa == 2) b(0x62), b(0xf1), b(0xfe), b(0x48), b(0x7f), b(0x05 | i << 3), d32(OUT(OUT_VEC) + i * 64);
        else if (isa == 1) b(0xc5), b(0xfe), b(0x7f), b(0x05 | i << 3), d32(OUT(OUT_VEC) + i * 64);
        else b(0xf3), b(0x0f), b(0x7f), b(0x05 | i << 3), d32(OUT(OUT_VEC) + i * 64);
    }
    b(0x0f), b(0xae), b(0x1d), d32(OUT(OUT_FX) + 0x70); // stmxcsr
    b(0xdd), b(0x35), d32(OUT(OUT_FX));                 // fnsave
    if (isa == 2)
        for (unsigned i = 0; i < 8; ++i) b(0xc4), b(0xe1), b(0xf8), b(0x91), b(0x05 | i << 3), d32(OUT(OUT_K) + i * 8);
    b(0xfc); // cld: 64-bit code expects DF clear
    // ESP off the case's stack, which run_case hashes whole: 64-bit code may find what lies below
    // its red zone written over (a translation may keep its own data there).
    b(0xbc), d32(OUT(OUT_SIZE));
    b(0xea), d32(0), w16(0x33);
}

// ---------------------------------------------------------------------------------------------
// The 64-bit side: entry with r8..r15 and xmm8..15 set, the way back, and a helper 32-bit code
// calls far.

extern void fz_enter(uint32_t code);
uint64_t fz_saved_rsp, fz_high[8];
uint8_t fz_xhigh[8 * 32] __attribute__((aligned(32)));
uint8_t fz_avx;
__asm__(".text\n"
        ".globl fz_enter\n"
        "fz_enter:\n"
        " push %rbx\n push %rbp\n push %r12\n push %r13\n push %r14\n push %r15\n"
        " mov %rsp, fz_saved_rsp(%rip)\n"
        " mov $0x2b, %eax\n mov %eax, %ds\n mov %eax, %es\n"
        " mov fz_high(%rip), %r8\n mov fz_high+8(%rip), %r9\n mov fz_high+16(%rip), %r10\n"
        " mov fz_high+24(%rip), %r11\n mov fz_high+32(%rip), %r12\n mov fz_high+40(%rip), %r13\n"
        " mov fz_high+48(%rip), %r14\n mov fz_high+56(%rip), %r15\n"
        " cmpb $0, fz_avx(%rip)\n je 1f\n"
        " vmovdqu fz_xhigh(%rip), %ymm8\n vmovdqu fz_xhigh+32(%rip), %ymm9\n vmovdqu fz_xhigh+64(%rip), %ymm10\n"
        " vmovdqu fz_xhigh+96(%rip), %ymm11\n vmovdqu fz_xhigh+128(%rip), %ymm12\n vmovdqu fz_xhigh+160(%rip), %ymm13\n"
        " vmovdqu fz_xhigh+192(%rip), %ymm14\n vmovdqu fz_xhigh+224(%rip), %ymm15\n jmp 2f\n"
        "1: movdqu fz_xhigh(%rip), %xmm8\n movdqu fz_xhigh+32(%rip), %xmm9\n movdqu fz_xhigh+64(%rip), %xmm10\n"
        " movdqu fz_xhigh+96(%rip), %xmm11\n movdqu fz_xhigh+128(%rip), %xmm12\n movdqu fz_xhigh+160(%rip), %xmm13\n"
        " movdqu fz_xhigh+192(%rip), %xmm14\n movdqu fz_xhigh+224(%rip), %xmm15\n"
        "2: pushq $0x23\n push %rdi\n lretq\n"
        ".globl fz_back\n"
        "fz_back:\n"
        " mov %r8, 0x34000040\n mov %r9, 0x34000048\n mov %r10, 0x34000050\n mov %r11, 0x34000058\n"
        " mov %r12, 0x34000060\n mov %r13, 0x34000068\n mov %r14, 0x34000070\n mov %r15, 0x34000078\n"
        " cmpb $0, fz_avx(%rip)\n je 1f\n"
        " vmovdqu %ymm8, 0x34000600\n vmovdqu %ymm9, 0x34000620\n vmovdqu %ymm10, 0x34000640\n"
        " vmovdqu %ymm11, 0x34000660\n vmovdqu %ymm12, 0x34000680\n vmovdqu %ymm13, 0x340006a0\n"
        " vmovdqu %ymm14, 0x340006c0\n vmovdqu %ymm15, 0x340006e0\n vzeroupper\n jmp 2f\n"
        "1: movdqu %xmm8, 0x34000600\n movdqu %xmm9, 0x34000620\n movdqu %xmm10, 0x34000640\n"
        " movdqu %xmm11, 0x34000660\n movdqu %xmm12, 0x34000680\n movdqu %xmm13, 0x340006a0\n"
        " movdqu %xmm14, 0x340006c0\n movdqu %xmm15, 0x340006e0\n"
        "2: mov fz_saved_rsp(%rip), %rsp\n"
        " pop %r15\n pop %r14\n pop %r13\n pop %r12\n pop %rbp\n pop %rbx\n ret\n"
        // Called far from 32-bit code: uses r9 and r14, which 32-bit code cannot change.
        ".globl fz_helper64\n"
        "fz_helper64:\n"
        " lea 7(%rax,%rcx,2), %eax\n add %r9d, %eax\n xor %r14d, %edx\n lretl\n");
extern char fz_back[];

static sigjmp_buf fz_jump;
static volatile sig_atomic_t fz_running;
static struct {
    int sig, code;
    uint64_t addr, trapno, err, rip, flags, cs, gpr[8], high[8];
    uint8_t xhigh[8][16];
    uint64_t fip; // the x87's last instruction pointer in the frame
} fz_fault;

static void on_signal(int sig, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    greg_t *g = uc->uc_mcontext.gregs;
    if (!fz_running) {
        signal(sig, SIG_DFL);
        return;
    }
    fz_fault.sig = sig, fz_fault.code = info->si_code, fz_fault.addr = (uint64_t)(uintptr_t)info->si_addr;
    fz_fault.trapno = (uint64_t)g[REG_TRAPNO], fz_fault.err = (uint64_t)g[REG_ERR];
    fz_fault.rip = (uint64_t)g[REG_RIP], fz_fault.flags = (uint64_t)g[REG_EFL];
    fz_fault.cs = (uint64_t)g[REG_CSGSFS] & 0xffff;
    static const int order[8] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI};
    for (int i = 0; i < 8; ++i) fz_fault.gpr[i] = (uint64_t)g[order[i]];
    static const int high[8] = {REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
    for (int i = 0; i < 8; ++i) fz_fault.high[i] = (uint64_t)g[high[i]];
    if (uc->uc_mcontext.fpregs) {
        for (int i = 0; i < 8; ++i) memcpy(fz_fault.xhigh[i], &uc->uc_mcontext.fpregs->_xmm[8 + i], 16);
        fz_fault.fip = uc->uc_mcontext.fpregs->rip;
    }
    fz_running = 0;
    siglongjmp(fz_jump, 1);
}

static uint64_t fnv(const void *p, size_t n, uint64_t h) {
    const uint8_t *s = p;
    for (size_t i = 0; i < n; ++i) h = (h ^ s[i]) * 0x100000001b3ull;
    return h;
}
static void fill(void *p, size_t n) {
    uint32_t *w = p;
    for (size_t i = 0; i < n / 4; ++i) w[i] = rnd();
}

static unsigned opt_units = 24, opt_trunc = ~0u, opt_slots = CODE_SLOTS;
static unsigned opt_hot = 1;
static int opt_dump, opt_data, opt_xhigh_zero; // data=1: the data window's words, for a byte-wise comparison

// What a case starts from. The data, the stack and the initial vector state are from one stream, the
// code from another, so that cutting a case short (trunc=) changes no data.
static void set_state(uint64_t seed, unsigned index) {
    rng = seed * 0x9e3779b97f4a7c15ull ^ (uint64_t)index * 0xd1b54a32d192ed03ull ^ 0x5bd1e995u;
    fill((void *)(uintptr_t)DATA_BASE, DATA_SIZE);
    fill((void *)(uintptr_t)STACK_BASE, STACK_SIZE);
    fill((void *)(uintptr_t)INIT_BASE, 0x240);
    for (unsigned i = 0; i < 16; ++i) ((uint32_t *)(uintptr_t)(INIT_BASE + INIT_MASK))[i] = 0x3f;
    memset((void *)(uintptr_t)OUT_BASE, 0xa5, OUT_SIZE);
    for (int i = 0; i < 8; ++i) fz_high[i] = 0x8000000000000000ull | (uint64_t)rnd() << 16 | (uint64_t)i;
    fill(fz_xhigh, sizeof fz_xhigh);
    if (opt_xhigh_zero) memset(fz_xhigh, 0, sizeof fz_xhigh);
}

static void enter_case(void) {
    fz_fault.sig = 0;
    if (!sigsetjmp(fz_jump, 1)) {
        fz_running = 1;
        fz_enter((uint32_t)(uintptr_t)slot);
        fz_running = 0;
    }
    __asm__ volatile("fninit\n cld\n" ::: "memory");
    uint32_t mxcsr = 0x1f80;
    __asm__ volatile("ldmxcsr %0" ::"m"(mxcsr));
    if (fz_avx) __asm__ volatile("vzeroupper");
}

static void run_case(uint64_t seed, unsigned index) {
    set_state(seed, index);
    rng ^= 0x7f4a7c159e3779b9ull;
    slot = (uint8_t *)(uintptr_t)(CODE_BASE + (index % opt_slots) * CODE_SLOT);
    P = slot, code_end = slot + CODE_JIT - 64, overflow = 0, R = 0, stack_depth = 0, calls64 = 0;
    prologue();
    uint32_t unit_at[256];
    unsigned n = 0;
    for (unsigned u = 0; u < opt_units && u < opt_trunc && !overflow && P + 256 < code_end; ++u) {
        if (n < 256) unit_at[n++] = (uint32_t)(P - slot);
        unit(0);
    }
    code_end = slot + CODE_JIT, overflow = 0;
    epilogue();
    // epilogue's far jump target
    patch32(P - 6, (uint32_t)(uintptr_t)fz_back);

    if (opt_dump) {
        printf("c%u code %#x units", index, (unsigned)(uintptr_t)slot);
        for (unsigned i = 0; i < n; ++i) printf(" %u", unit_at[i]);
        printf("\n");
        for (uint8_t *q = slot; q < P; ++q) printf("%02x%s", *q, (q - slot) % 32 == 31 ? "\n" : "");
        printf("\n");
    }

    if (opt_hot > 1) mprotect(slot, CODE_JIT, PROT_READ | PROT_EXEC);
    enter_case();
    for (unsigned i = 1; i < opt_hot; ++i) {
        set_state(seed, index);
        memset(slot + CODE_JIT, 0, CODE_SLOT - CODE_JIT);
        enter_case();
    }
    if (opt_hot > 1) mprotect(slot, CODE_JIT, PROT_READ | PROT_WRITE | PROT_EXEC);

    // The stack from ESP up; of a case that ran to its end without calling 64-bit code, the whole
    // stack. Below ESP is not the program's to write (a signal frame may land there), but the
    // handlers here run on the alternate stack, so natively nothing but the case's code writes
    // there: code that lowers ESP (ENTER, SUB) and reads what it has not written reads what was
    // left there, and a translation that kept its own data below ESP would show (case 383 of seed 1
    // with isa=avx2: ENTER, then VPERMD from [ESP]). 64-bit code has a red zone of 128 bytes only,
    // below which the worker's translation of it keeps data, as signal frames may land there
    // (arch/x86_64/shadow_emit.c).
    uint32_t esp = fz_fault.sig ? (uint32_t)fz_fault.gpr[ESP]
                   : calls64    ? ((const uint32_t *)(uintptr_t)OUT(OUT_GPR))[ESP]
                                : STACK_BASE;
    if (esp < STACK_BASE || esp > STACK_BASE + STACK_SIZE) esp = STACK_BASE;
    uint64_t data = fnv((void *)(uintptr_t)DATA_BASE, DATA_SIZE, 0xcbf29ce484222325ull);
    if (opt_data)
        for (uint32_t at = 0; at < DATA_SIZE; at += 4)
            printf("c%u data %05x %08x\n", index, at, *(uint32_t *)(uintptr_t)(DATA_BASE + at));
    uint64_t stack = fnv((void *)(uintptr_t)esp, STACK_BASE + STACK_SIZE - esp, 0xcbf29ce484222325ull);
    if (fz_fault.sig) {
        uint32_t eip = (uint32_t)fz_fault.rip;
        unsigned bad = 0;
        for (int i = 0; i < 8; ++i) bad |= (fz_fault.high[i] != fz_high[i]) << i;
        for (int i = 0; i < 8; ++i) bad |= (memcmp(fz_fault.xhigh[i], fz_xhigh + i * 32, 16) != 0) << (8 + i);
        printf("c%u sig %d code %d addr %#x trap %lu err %#lx eip %s%#x cs %#lx fl %#lx", index, fz_fault.sig,
               fz_fault.code, (unsigned)fz_fault.addr, (unsigned long)fz_fault.trapno, (unsigned long)fz_fault.err,
               eip >= (uint32_t)(uintptr_t)slot && eip < (uint32_t)(uintptr_t)slot + CODE_SLOT ? "+" : "",
               eip >= (uint32_t)(uintptr_t)slot && eip < (uint32_t)(uintptr_t)slot + CODE_SLOT
                   ? eip - (uint32_t)(uintptr_t)slot
                   : eip,
               (unsigned long)fz_fault.cs, (unsigned long)fz_fault.flags);
        for (int i = 0; i < 8; ++i) printf(" %08x", (uint32_t)fz_fault.gpr[i]);
        uint32_t fip = (uint32_t)fz_fault.fip, base = (uint32_t)(uintptr_t)slot;
        printf(" d %016llx s %016llx hi %#x fip %s%#x\n", (unsigned long long)data, (unsigned long long)stack, bad,
               fip >= base && fip < base + CODE_SLOT ? "+" : "", fip >= base && fip < base + CODE_SLOT ? fip - base : fip);
        return;
    }
    const uint32_t *gpr = (const uint32_t *)(uintptr_t)OUT(OUT_GPR);
    uint8_t fx[0x74];
    memcpy(fx, (void *)(uintptr_t)OUT(OUT_FX), sizeof fx);
    uint64_t fxh = fnv(fx, sizeof fx, 0xcbf29ce484222325ull);
    uint64_t vec = fnv((void *)(uintptr_t)OUT(OUT_VEC), 0x240, 0xcbf29ce484222325ull);
    unsigned bad = 0;
    const uint64_t *high = (const uint64_t *)(uintptr_t)OUT(OUT_HIGH);
    for (int i = 0; i < 8; ++i) bad |= (high[i] != fz_high[i]) << i;
    for (int i = 0; i < 8; ++i)
        bad |= (memcmp((void *)(uintptr_t)(OUT(OUT_XHIGH) + i * 32), fz_xhigh + i * 32, fz_avx ? 32 : 16) != 0) << (8 + i);
    printf("c%u ok", index);
    for (int i = 0; i < 8; ++i) printf(" %08x", gpr[i]);
    printf(" fl %08x seg", *(const uint32_t *)(uintptr_t)OUT(OUT_FLAGS));
    for (int i = 0; i < 6; ++i) printf(" %x", ((const uint16_t *)(uintptr_t)OUT(OUT_SEG))[i]);
    printf(" fx %016llx v %016llx d %016llx s %016llx hi %#x\n", (unsigned long long)fxh, (unsigned long long)vec,
           (unsigned long long)data, (unsigned long long)stack, bad);
    if (opt_dump) {
        printf("c%u fx", index);
        for (int i = 0; i < (int)sizeof fx; i += 4) printf("%s%08x", i % 64 ? " " : "\n  ", *(uint32_t *)(fx + i));
        printf("\nc%u vec", index);
        for (int i = 0; i < 0x240; i += 4)
            printf("%s%08x", i % 64 ? " " : "\n  ", *(uint32_t *)(uintptr_t)(OUT(OUT_VEC) + (unsigned)i));
        printf("\nc%u stack", index);
        for (uint32_t at = STACK_START - 0x400; at < STACK_START + 0x40; at += 4)
            printf("%s%08x", at % 32 ? " " : "\n  ", *(uint32_t *)(uintptr_t)at);
        printf("\n");
    }
}

static void *map_at(uint32_t addr, size_t size, int prot) {
    void *p = mmap((void *)(uintptr_t)addr, size, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != (void *)(uintptr_t)addr) {
        fprintf(stderr, "mmap %#x failed\n", addr);
        exit(1);
    }
    return p;
}

static unsigned parse_cats(const char *list) {
    unsigned mask = 0;
    char buf[256];
    snprintf(buf, sizeof buf, "%s", list);
    for (char *t = strtok(buf, ","); t; t = strtok(NULL, ",")) {
        int found = 0;
        for (int c = 0; c < CAT_COUNT; ++c)
            if (!strcmp(t, cat_names[c])) mask |= 1u << c, found = 1;
        if (!found) {
            fprintf(stderr, "unknown category %s\n", t);
            exit(2);
        }
    }
    return mask;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0); // a case that brings the process down leaves the lines before it
    uint64_t seed = 1;
    unsigned count = 200, first = 0;
    // Off unless asked for: what the worker is known to do otherwise (runtime/refactor/05-engine.md,
    // "32-bit code").
    enabled = ((1u << CAT_COUNT) - 1) & ~(1u << CAT_O16STACK | 1u << CAT_ADDR16 | 1u << CAT_CSW | 1u << CAT_VVVV);
    for (int i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (!strncmp(a, "seed=", 5)) seed = strtoull(a + 5, NULL, 0);
        else if (!strncmp(a, "count=", 6)) count = (unsigned)strtoul(a + 6, NULL, 0);
        else if (!strncmp(a, "first=", 6)) first = (unsigned)strtoul(a + 6, NULL, 0);
        else if (!strncmp(a, "units=", 6)) opt_units = (unsigned)strtoul(a + 6, NULL, 0);
        else if (!strncmp(a, "trunc=", 6)) opt_trunc = (unsigned)strtoul(a + 6, NULL, 0);
        else if (!strncmp(a, "hot=", 4)) opt_hot = (unsigned)strtoul(a + 4, NULL, 0);
        else if (!strncmp(a, "slots=", 6)) opt_slots = (unsigned)strtoul(a + 6, NULL, 0) % (CODE_SLOTS + 1);
        else if (!strncmp(a, "only=", 5)) enabled = parse_cats(a + 5) | 1u << CAT_GPR;
        else if (!strncmp(a, "skip=", 5)) enabled &= ~parse_cats(a + 5);
        else if (!strncmp(a, "add=", 4)) enabled |= parse_cats(a + 4);
        else if (!strcmp(a, "isa=sse")) isa = 0;
        else if (!strcmp(a, "isa=avx2")) isa = 1;
        else if (!strcmp(a, "isa=avx512")) isa = 2;
        else if (!strcmp(a, "dump")) opt_dump = 1;
        else if (!strcmp(a, "data")) opt_data = 1;
        // xmm8-15 of the 64-bit code zero: an XRSTOR that leaves SSE or AVX state initial in 32-bit
        // code leaves it so in the worker only then (keep_wide_registers, engine/shadow).
        else if (!strcmp(a, "xhigh=zero")) opt_xhigh_zero = 1;
        else if (!strcmp(a, "defined")) opt_defined = 1;
        else {
            fprintf(stderr, "unknown argument %s\n", a);
            return 2;
        }
    }
    fz_avx = isa >= 1;
    map_at(CODE_BASE, CODE_SLOT * CODE_SLOTS, PROT_READ | PROT_WRITE | PROT_EXEC);
    map_at(DATA_BASE, DATA_SIZE, PROT_READ | PROT_WRITE);
    map_at(STACK_BASE, STACK_SIZE, PROT_READ | PROT_WRITE);
    map_at(OUT_BASE, 0x2000, PROT_READ | PROT_WRITE);
    void *ro = map_at(RO_BASE, 0x1000, PROT_READ | PROT_WRITE);
    memset(ro, 0x5a, 0x1000);
    mprotect(ro, 0x1000, PROT_READ);

    static uint8_t altstack[1 << 16];
    stack_t ss = {.ss_sp = altstack, .ss_size = sizeof altstack};
    sigaltstack(&ss, NULL);
    struct sigaction action = {.sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    sigemptyset(&action.sa_mask);
    int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; ++i) sigaction(sigs[i], &action, NULL);

    for (unsigned i = first; i < first + count; ++i) run_case(seed, i);
    printf("DONE\n");
    return 0;
}
