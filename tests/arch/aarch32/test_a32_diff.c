// The AArch32 front end (runtime/arch/aarch32/lift.h) against qemu-arm: thousands of A32 and T32
// snippets, hand-picked and generated (every family of integer instruction, with random registers,
// flags, GE and Q, conditions, IT blocks, memory over a data page, branches and interworking; VFP,
// Advanced SIMD, their loads and stores, the crypto instructions and CRC32 over random D0-D31 and
// FPSCR; VFP again on ordinary operands under the FPSCR a back end may compute with itself), run
// once by a32_oracle.c under qemu-arm (-cpu max: ARMv8's AArch32) and three times here, lifted by
// aarch32_lift_block: through the IR interpreter optimized and not, and through the x86-64 IR JIT
// (arch/ir/emit_x86_64.c). Every run must give qemu's registers, NZCV, Q, GE and data page, or the
// same signal at the same place with the registers before the instruction (the precise state),
// and qemu's D0-D31 and FPSCR.
//
// run.sh (tests/arch/run.sh aarch32) builds the oracle with zig and says where it and qemu-arm are:
//   A32_ORACLE   the oracle, an ARM Linux executable
//   A32_QEMU     qemu-arm (or qemu-arm-static)
//   A32_WORK     a directory for the case files (default: /tmp)
//   A32_DIFF_SEED, A32_DIFF_COUNT (rounds of the generators, default 400), A32_DIFF_VERBOSE
//   A32_DIFF_WORDS  "a:XXXXXXXX t:XXXXXXXX ...": only these A32 or T32 (first halfword high) words
// Without the oracle or qemu it says it skipped, and why.

#include "a32_case.h"

#include "arch/aarch32/lift.h"
#include "arch/aarch64/cpu_state.h"
#include "arch/ir/emit_x86_64.h"
#include "arch/ir/ir_interp.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

// ---- Random -------------------------------------------------------------------------------------

static uint64_t rng = 0x41334132u;
static uint32_t rnd(void) {
    uint64_t z = (rng += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return (uint32_t)(z ^ (z >> 31));
}
static uint32_t rn_(uint32_t n) { return rnd() % n; }
static int coin(void) { return rnd() & 1; }
static unsigned low(void) { return rn_(8); }    // r0..r7
static unsigned reg(void) { return rn_(13); }   // r0..r12
static uint32_t value(void) {
    static const uint32_t special[] = {0, 1, 2, 0x7fffffffu, 0x80000000u, 0xffffffffu, 0xfffffffeu, 0x8000u,
                                       0x7fffu, 0xffff8000u, 0x80u, 0x7fu, 0xff, 0xffffu, 0x10000u, 31, 32, 33};
    switch (rn_(4)) {
    case 0: return special[rn_(sizeof special / sizeof special[0])];
    case 1: return rn_(64);
    default: return rnd();
    }
}

// ---- Cases ---------------------------------------------------------------------------------------

enum { SNIPPET = 0x80, MAX_CASES = 60000 };

typedef struct Case {
    A32CaseIn in;
    char name[48];
    uint64_t entry_key, end_key;
    uint32_t end; // where the snippet's code ends (its end stub)
} Case;

static Case *cases;
static unsigned ncases;

typedef struct Snip {
    int thumb;
    unsigned char bytes[A32_CODE_SIZE - SNIPPET - 96];
    unsigned len;
} Snip;

static void put32(unsigned char *p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = (unsigned char)(v >> (8 * i));
}
static uint32_t get32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static void a32(Snip *s, uint32_t w) { put32(s->bytes + s->len, w), s->len += 4; }
static void t16(Snip *s, uint32_t hw) {
    s->bytes[s->len++] = (unsigned char)hw;
    s->bytes[s->len++] = (unsigned char)(hw >> 8);
}
static void t32(Snip *s, uint32_t hw1, uint32_t hw2) { t16(s, hw1), t16(s, hw2); }
// Where the next instruction goes, as an address.
static uint32_t here(const Snip *s) { return A32_CODE_BASE + SNIPPET + s->len; }

static Case *cur;

static void begin(const char *name, int thumb, Snip *s) {
    if (ncases == MAX_CASES) {
        fprintf(stderr, "too many cases\n");
        exit(1);
    }
    cur = &cases[ncases];
    memset(cur, 0, sizeof *cur);
    snprintf(cur->name, sizeof cur->name, "%s", name);
    cur->in.magic = A32_MAGIC;
    for (int i = 0; i < 13; ++i) cur->in.r[i] = value();
    cur->in.r[13] = A32_DATA_BASE + 0x300;
    cur->in.r[14] = value();
    cur->in.apsr = rnd() & 0xf80f0000u;
    for (int i = 0; i < 32; ++i) cur->in.d[i] = (uint64_t)value() << 32 | value();
    for (unsigned i = 0; i < A32_DATA_SIZE; ++i) cur->in.data[i] = (unsigned char)rnd();
    memset(s, 0, sizeof *s);
    s->thumb = thumb;
}

// The code page: the entry stub (A32) at its start, the snippet at SNIPPET, the end stub after it
// (A32 after a `bx pc` from T32), and the stubs' words. See a32_case.h for the context.
static void finish(Snip *s) {
    unsigned char *code = cur->in.code;
    memset(code, 0, A32_CODE_SIZE);
    static const uint32_t entry[] = {
        0xe92d4ff0u, // push {r4-r11, lr}
        0xed2d8b10u, // vpush {d8-d15}
        0xe59fc030u, // ldr r12, [pc, #48]: the context
        0xe58cd044u, // str sp, [r12, #68]
        0xe28c0050u, // add r0, r12, #80
        0xecb00b20u, // vldmia r0!, {d0-d15}
        0xecd00b20u, // vldmia r0, {d16-d31}
        0xe59c0048u, // ldr r0, [r12, #72]
        0xeee10a10u, // vmsr fpscr, r0
        0xe59c0040u, // ldr r0, [r12, #64]
        0xe12cf000u, // msr APSR_nzcvqg, r0
        0xe59cd034u, // ldr sp, [r12, #52]
        0xe59ce038u, // ldr lr, [r12, #56]
        0xe89c1fffu, // ldm r12, {r0-r12}
        0xe51ff004u, // ldr pc, [pc, #-4]: to the snippet, interworking
    };
    for (unsigned i = 0; i < 15; ++i) put32(code + 4 * i, entry[i]);
    uint32_t start = A32_CODE_BASE + SNIPPET;
    cur->entry_key = s->thumb ? (start | 1u) : start;
    put32(code + 60, (uint32_t)cur->entry_key);
    put32(code + 64, A32_CTX_BASE);
    if (s->thumb && (s->len & 3u)) t16(s, 0xbf00); // nop: the end stub is word aligned
    memcpy(code + SNIPPET, s->bytes, s->len);
    uint32_t end = start + s->len, e = SNIPPET + s->len;
    cur->end = end;
    cur->end_key = s->thumb ? (end | 1u) : end;
    if (s->thumb) {
        code[e] = 0x78, code[e + 1] = 0x47; // bx pc
        code[e + 2] = 0xc0, code[e + 3] = 0x46; // nop
        e += 4;
    }
    static const uint32_t stub[] = {
        0xe58fc03cu, // str r12, [pc, #60]: to the save word
        0xe59fc03cu, // ldr r12, [pc, #60]: the context
        0xe88c0fffu, // stm r12, {r0-r11}
        0xe58cd034u, // str sp, [r12, #52]
        0xe58ce038u, // str lr, [r12, #56]
        0xe10f0000u, // mrs r0, APSR
        0xe58c0040u, // str r0, [r12, #64]
        0xeef10a10u, // vmrs r0, fpscr
        0xe58c0048u, // str r0, [r12, #72]
        0xe28c0050u, // add r0, r12, #80
        0xeca00b20u, // vstmia r0!, {d0-d15}
        0xecc00b20u, // vstmia r0, {d16-d31}
        0xe59f000cu, // ldr r0, [pc, #12]: r12
        0xe58c0030u, // str r0, [r12, #48]
        0xe59cd044u, // ldr sp, [r12, #68]
        0xecbd8b10u, // vpop {d8-d15}
        0xe8bd8ff0u, // pop {r4-r11, pc}
        0,           // the save word
        A32_CTX_BASE,
    };
    for (unsigned i = 0; i < 19; ++i) put32(code + e + 4 * i, stub[i]);
    ++ncases;
}

// A base register for memory: an address in the data page's middle, word aligned or not.
static void set_base(unsigned r, int aligned) {
    cur->in.r[r] = A32_DATA_BASE + 0x180 + 4 * rn_(32) + (aligned ? 0 : rn_(4));
}

// ---- A32 generators ------------------------------------------------------------------------------

static uint32_t cond(void) { return coin() ? 14u : rn_(15); }
static uint32_t A(uint32_t cond_, uint32_t rest) { return cond_ << 28 | rest; }

static void g_dp(int form) {
    Snip s;
    begin(form == 0 ? "a32 dp imm" : form == 1 ? "a32 dp reg" : "a32 dp rsr", 0, &s);
    for (unsigned n = 1 + rn_(3); n--;) {
        unsigned op = rn_(16), sf = (op >= 8 && op <= 11) ? 1 : coin();
        unsigned rd = reg(), rn = rn_(20) == 0 ? 15 : reg(), rm = reg();
        // The fields the instruction does not use should be zero; qemu (as an implementation may)
        // makes them UNDEFINED otherwise.
        if (op == 13 || op == 15) rn = 0;
        if (op >= 8 && op <= 11) rd = 0;
        if (form == 0) a32(&s, A(cond(), 1u << 25 | op << 21 | sf << 20 | rn << 16 | rd << 12 | rn_(16) << 8 | rn_(256)));
        else if (form == 1) a32(&s, A(cond(), op << 21 | sf << 20 | rn << 16 | rd << 12 | rn_(32) << 7 | rn_(4) << 5 | (rn_(20) ? rm : 15)));
        else a32(&s, A(cond(), op << 21 | sf << 20 | (rn == 15 ? 1 : rn) << 16 | rd << 12 | reg() << 8 | rn_(4) << 5 | 1u << 4 | rm));
    }
    finish(&s);
}

static void g_mul(void) {
    Snip s;
    begin("a32 multiply", 0, &s);
    unsigned rd = reg(), rn = reg(), rm = reg(), ra = reg(), hi = reg();
    while (hi == ra) hi = reg();
    switch (rn_(9)) {
    case 0: a32(&s, A(cond(), coin() << 20 | rd << 16 | rm << 8 | 0x90 | rn)); break;                // MUL
    case 1: a32(&s, A(cond(), 1u << 21 | coin() << 20 | rd << 16 | ra << 12 | rm << 8 | 0x90 | rn)); break; // MLA
    case 2: a32(&s, A(cond(), 0x00600090u | rd << 16 | ra << 12 | rm << 8 | rn)); break;              // MLS
    case 3: a32(&s, A(cond(), 0x00400090u | hi << 16 | ra << 12 | rm << 8 | rn)); break;              // UMAAL
    default: { // UMULL, UMLAL, SMULL, SMLAL
        unsigned op = 4 + rn_(4);
        a32(&s, A(cond(), op << 21 | coin() << 20 | hi << 16 | ra << 12 | rm << 8 | 0x90 | rn));
        break;
    }
    }
    finish(&s);
}

static void g_halfmul(void) {
    Snip s;
    begin("a32 halfword multiply", 0, &s);
    unsigned rd = reg(), rn = reg(), rm = reg(), ra = reg(), op = rn_(4), xy = rn_(4);
    while (op == 2 && rd == ra) rd = reg();
    if (op == 3 || (op == 1 && (xy & 1))) ra = 0; // SMULxy, SMULWy: Ra should be zero
    a32(&s, A(cond(), 0x01000080u | op << 21 | rd << 16 | ra << 12 | rm << 8 | xy << 5 | rn));
    finish(&s);
}

static void g_media(void) {
    Snip s;
    begin("a32 media", 0, &s);
    unsigned rd = reg(), rn = reg(), rm = reg(), ra = reg(), c = cond();
    switch (rn_(14)) {
    case 0: { // parallel add/subtract
        static const unsigned fam[6] = {1, 2, 3, 5, 6, 7}, kind[6] = {0, 1, 2, 3, 4, 7};
        a32(&s, A(c, 0x06000f10u | fam[rn_(6)] << 20 | rn << 16 | rd << 12 | kind[rn_(6)] << 5 | rm));
        break;
    }
    case 1: a32(&s, A(c, 0x06800fb0u | rn << 16 | rd << 12 | rm)); break; // SEL
    case 2: a32(&s, A(c, 0x06800010u | rn << 16 | rd << 12 | rn_(32) << 7 | coin() << 6 | rm)); break; // PKH
    case 3: { // the extends, with rotations, with and without add
        static const unsigned o[6] = {0, 2, 3, 4, 6, 7};
        a32(&s, A(c, 0x06800070u | o[rn_(6)] << 20 | (coin() ? 15 : rn) << 16 | rd << 12 | rn_(4) << 10 | rm));
        break;
    }
    case 4: a32(&s, A(c, 0x06a00010u | coin() << 22 | rn_(32) << 16 | rd << 12 | rn_(32) << 7 | coin() << 6 | rm)); break; // SSAT, USAT
    case 5: a32(&s, A(c, 0x06a00f30u | coin() << 22 | rn_(16) << 16 | rd << 12 | rm)); break; // SSAT16, USAT16
    case 6: { // REV, REV16, RBIT, REVSH
        static const uint32_t w[4] = {0x06bf0f30u, 0x06bf0fb0u, 0x06ff0f30u, 0x06ff0fb0u};
        a32(&s, A(c, w[rn_(4)] | rd << 12 | rm));
        break;
    }
    case 7: a32(&s, A(c, 0x016f0f10u | rd << 12 | rm)); break; // CLZ
    case 8: a32(&s, A(c, 0x01000050u | rn_(4) << 21 | rn << 16 | rd << 12 | rm)); break; // QADD family
    case 9: { // SMLAD, SMLSD, SMUAD, SMUSD, SMLALD, SMLSLD, SMMLA, SMMUL, SMMLS, SDIV, UDIV
        unsigned hi = reg();
        while (hi == ra) hi = reg();
        switch (rn_(6)) {
        case 0: a32(&s, A(c, 0x07000010u | rd << 16 | (coin() ? 15 : ra) << 12 | rm << 8 | rn_(4) << 5 | rn)); break;
        case 1: a32(&s, A(c, 0x07400010u | hi << 16 | ra << 12 | rm << 8 | rn_(4) << 5 | rn)); break;
        case 2: a32(&s, A(c, 0x07500010u | rd << 16 | (coin() ? 15 : ra) << 12 | rm << 8 | coin() << 5 | rn)); break;
        case 3: a32(&s, A(c, 0x075000d0u | rd << 16 | ra << 12 | rm << 8 | coin() << 5 | rn)); break;
        default: a32(&s, A(c, (coin() ? 0x0710f010u : 0x0730f010u) | rd << 16 | rm << 8 | rn)); break;
        }
        break;
    }
    case 10: a32(&s, A(c, 0x07800010u | rd << 16 | (coin() ? 15 : ra) << 12 | rm << 8 | rn)); break; // USAD8, USADA8
    case 11: { // SBFX, UBFX
        unsigned lsb = rn_(32), w = rn_(32 - lsb);
        a32(&s, A(c, (coin() ? 0x07a00050u : 0x07e00050u) | w << 16 | rd << 12 | lsb << 7 | rn));
        break;
    }
    case 12: { // BFI, BFC
        unsigned lsb = rn_(32), msb = lsb + rn_(32 - lsb);
        a32(&s, A(c, 0x07c00010u | msb << 16 | rd << 12 | lsb << 7 | (coin() ? 15 : rn)));
        break;
    }
    default: { // MOVW, MOVT, MRS, MSR
        switch (rn_(4)) {
        case 0: a32(&s, A(c, 0x03000000u | rn_(16) << 16 | rd << 12 | rn_(4096))); break;
        case 1: a32(&s, A(c, 0x03400000u | rn_(16) << 16 | rd << 12 | rn_(4096))); break;
        case 2: a32(&s, A(c, 0x010f0000u | rd << 12)); break;
        default: a32(&s, A(c, 0x0120f000u | (1 + rn_(3)) << 18 | rm)); break;
        }
        break;
    }
    }
    finish(&s);
}

static void g_ls(void) {
    Snip s;
    begin("a32 load/store", 0, &s);
    unsigned rt = reg(), rn = reg(), rm = reg(), c = cond();
    while (rn == rt) rn = reg();
    while (rm == rn || rm == rt) rm = reg();
    unsigned p = rn_(4) != 0, u = coin(), w = p ? coin() : 0, l = coin();
    set_base(rn, coin());
    cur->in.r[rm] = rn_(64);
    switch (rn_(3)) {
    case 0: // word and byte, immediate or register
        if (coin()) a32(&s, A(c, 0x04000000u | p << 24 | u << 23 | coin() << 22 | w << 21 | l << 20 | rn << 16 | rt << 12 | rn_(128)));
        else a32(&s, A(c, 0x06000000u | p << 24 | u << 23 | coin() << 22 | w << 21 | l << 20 | rn << 16 | rt << 12 | rn_(3) << 7 | rn_(2) << 5 | rm));
        break;
    case 1: { // halfwords and signed bytes
        unsigned op2 = l ? 1 + rn_(3) : 1, imm = coin();
        uint32_t off = imm ? (rn_(16) << 8 | rn_(16)) : rm;
        a32(&s, A(c, 0x00000090u | p << 24 | u << 23 | imm << 22 | w << 21 | l << 20 | rn << 16 | rt << 12 | op2 << 5 | off));
        break;
    }
    default: { // LDRD, STRD
        rt &= ~1u;
        if (rt == 12) rt = 10;
        while (rn == rt || rn == rt + 1) rn = reg();
        while (rm == rn || rm == rt || rm == rt + 1) rm = reg();
        set_base(rn, 1);
        cur->in.r[rm] = 4 * rn_(16);
        unsigned imm = coin();
        uint32_t off = imm ? (rn_(16) << 4 | 4 * rn_(4)) : rm;
        a32(&s, A(c, 0x000000d0u | (l ? 0 : 0x20u) | p << 24 | u << 23 | imm << 22 | w << 21 | rn << 16 | rt << 12 | off));
        break;
    }
    }
    finish(&s);
}

static void g_ldm(void) {
    Snip s;
    begin("a32 ldm/stm", 0, &s);
    unsigned rn = reg(), l = coin(), w = coin();
    uint32_t list = rnd() & 0x5fffu; // r0..r12, r14
    if (w) list &= ~(1u << rn);
    if (!list) list = 1u << ((rn + 1) % 13);
    set_base(rn, 1);
    a32(&s, A(cond(), 0x08000000u | rn_(4) << 23 | w << 21 | l << 20 | rn << 16 | list));
    finish(&s);
}

static void g_excl(void) {
    Snip s;
    begin("a32 exclusive", 0, &s);
    unsigned rn = reg(), rt = reg() & ~1u, rd = reg(), size = rn_(4); // word, doubleword, byte, halfword
    if (rt == 12) rt = 10;
    while (rn == rt || rn == rt + 1) rn = reg();
    while (rd == rn || rd == rt || rd == rt + 1) rd = reg();
    set_base(rn, 1);
    if (size == 1) cur->in.r[rn] &= ~7u;
    unsigned v = rn_(3);
    if (v != 2) a32(&s, 0xe1900f9fu | size << 21 | rn << 16 | (v ? (rt ^ 1) & ~1u : rt) << 12);     // LDREX*
    if (v == 1) a32(&s, 0xf57ff01fu);                                                        // CLREX
    a32(&s, A(cond(), 0x01800f90u | size << 21 | rn << 16 | rd << 12 | rt));               // STREX*
    finish(&s);
}

// Branches, calls and interworking, with a condition before.
static void g_branch(void) {
    Snip s;
    begin("a32 branches", 0, &s);
    unsigned ra = reg(), rb = reg(), rc = reg();
    a32(&s, A(14, 0x01500000u | ra << 16 | rb)); // cmp ra, rb
    switch (rn_(6)) {
    case 0: // b<c> over one instruction
        a32(&s, A(cond(), 0x0a000000u));             // to +8
        a32(&s, A(14, 0x02800001u | rc << 16 | rc << 12)); // add rc, rc, #1
        break;
    case 1: { // bl<c> to a function that returns with bx lr
        a32(&s, A(cond(), 0x0b000000u));                         // bl +8
        a32(&s, A(14, 0x0a000001u));                             // b +12: over the function
        a32(&s, A(14, 0x02800005u | rc << 16 | rc << 12));       // add rc, rc, #5
        a32(&s, A(14, 0x012fff1eu));                             // bx lr
        break;
    }
    case 2: { // blx to T32 code that returns with bx lr
        a32(&s, 0xfa000000u);                                    // blx +8 (to the T32 code)
        a32(&s, A(14, 0x0a000000u));                             // b +8: over it
        t16(&s, 0x3000u | (rc & 7) << 8 | 7);                     // adds r(rc&7), #7
        t16(&s, 0x4770u);                                        // bx lr
        break;
    }
    case 3: { // ldr pc (interworking): the address in a register, with a condition
        a32(&s, A(14, 0xe28f0004u & 0x0fffffffu) | rc << 12);    // add rc, pc, #4: the address of the A32 target
        a32(&s, A(cond(), 0x01a0f000u | rc));                     // mov<c> pc, rc
        a32(&s, A(14, 0x02800001u | rb << 16 | rb << 12));       // add rb, rb, #1
        break;
    }
    case 4: { // push {lr}; bl; pop {pc}
        a32(&s, A(14, 0x0b000001u));                              // bl +12
        a32(&s, A(14, 0x0a000002u));                              // b +16: past the function
        a32(&s, 0xe1a00000u);                                     // nop
        a32(&s, A(14, 0x092d4000u));                              // push {lr}
        a32(&s, A(14, 0x08bd8000u));                              // pop {pc}
        break;
    }
    default: { // bx to T32 by a register with bit 0, and back with bx
        uint32_t t = here(&s) + 12;
        a32(&s, A(14, 0x03000000u | rc << 12 | ((t | 1u) & 0xfffu) | ((t >> 12) & 0xfu) << 16)); // movw rc, #lo
        a32(&s, A(14, 0x03400000u | rc << 12 | ((t >> 16) & 0xfffu) | ((t >> 28) & 0xfu) << 16)); // movt rc, #hi
        a32(&s, A(14, 0x012fff10u | rc));                        // bx rc
        t16(&s, 0x4678u);                                        // mov r0, pc (T32: +4)
        t16(&s, 0xbf00u);                                        // nop
        t16(&s, 0x4778u);                                        // bx pc: back to A32, at +4 (aligned)
        t16(&s, 0x46c0u);                                        // nop (mov r8, r8)
        break;
    }
    }
    finish(&s);
}

static void g_a32_hand(void) {
    Snip s;
    // PC as an operand: +8.
    begin("a32 pc read", 0, &s);
    a32(&s, 0xe1a0000fu); // mov r0, pc
    a32(&s, 0xe28f1010u); // add r1, pc, #16
    a32(&s, 0xe08f2003u); // add r2, pc, r3
    a32(&s, 0xe59f3000u); // ldr r3, [pc, #0]: the word after the next
    a32(&s, 0xea000000u); // b +8: over the word
    a32(&s, 0x12345678u);
    finish(&s);
    begin("a32 cp15 tls", 0, &s);
    a32(&s, 0xee1d0f50u); // mrc p15, 0, r0, c13, c0, 2 (TPIDRURW)
    a32(&s, 0xee0d1f50u); // mcr p15, 0, r1, c13, c0, 2
    a32(&s, 0xee1d2f50u); // mrc p15, 0, r2, c13, c0, 2
    a32(&s, 0xee0d0f50u); // mcr p15, 0, r0, c13, c0, 2: back, for the oracle's own thread
    a32(&s, 0xee1d3f70u); // mrc p15, 0, r3, c13, c0, 3 (TPIDRURO)
    finish(&s);
    begin("a32 rrx", 0, &s);
    a32(&s, 0xe1b00061u); // movs r0, r1, rrx
    a32(&s, 0xe0b12062u); // adcs r2, r1, r2, rrx
    finish(&s);
    begin("a32 barriers", 0, &s);
    a32(&s, 0xf57ff05fu); // dmb sy
    a32(&s, 0xf57ff04fu); // dsb sy
    a32(&s, 0xf57ff06fu); // isb sy
    a32(&s, 0xe320f000u); // nop
    a32(&s, 0xf5d1f000u); // pld [r1]
    finish(&s);
    begin("a32 bx to an unaligned a32 address", 0, &s);
    a32(&s, 0xe28f1002u); // add r1, pc, #2: bit 1 set, bit 0 clear
    a32(&s, 0xe12fff11u); // bx r1: a PC alignment fault (SIGBUS) at the target
    finish(&s);
    begin("a32 udf", 0, &s);
    a32(&s, 0xe2800001u); // add r0, r0, #1
    a32(&s, 0xe7f000f0u); // udf #0
    finish(&s);
    begin("a32 vfp", 0, &s);
    a32(&s, 0xe2800001u); // add r0, r0, #1
    a32(&s, 0xee300a01u); // vadd.f32 s0, s0, s2
    finish(&s);
    begin("a32 neon", 0, &s);
    a32(&s, 0xe2800001u); // add r0, r0, #1
    a32(&s, 0xf2000840u); // vadd.i32 q0, q0, q0
    finish(&s);
    begin("a32 fault", 0, &s);
    a32(&s, 0xe2811001u); // add r1, r1, #1
    a32(&s, 0xe5900000u); // ldr r0, [r0]: r0 random, most likely unmapped
    finish(&s);
    cur->in.r[0] = 0x1000;
    begin("a32 ldrd unaligned", 0, &s);
    a32(&s, 0xe1c020d0u); // ldrd r2, r3, [r0]
    finish(&s);
    cur->in.r[0] = A32_DATA_BASE + 0x102;
}

// ---- T32 generators ------------------------------------------------------------------------------

// One 16-bit instruction that may stand in an IT block (or outside: then its flags are set).
static void t16_alu(Snip *s) {
    unsigned rd = low(), rn = low(), rm = low();
    switch (rn_(9)) {
    case 0: t16(s, rn_(3) << 11 | rn_(32) << 6 | rm << 3 | rd); break;          // LSL, LSR, ASR #imm
    case 1: t16(s, 0x1800u | rn_(4) << 9 | rm << 6 | rn << 3 | rd); break;       // ADD, SUB reg/imm3
    case 2: t16(s, 0x2000u | rn_(4) << 11 | rd << 8 | rn_(256)); break;          // MOV, CMP, ADD, SUB imm8
    case 3: case 4: t16(s, 0x4000u | rn_(16) << 6 | rm << 3 | rd); break;       // data processing
    case 5: { // ADD, CMP, MOV high registers (not PC, not SP)
        unsigned d = rn_(13), m = rn_(13), op = rn_(3);
        if (op == 1 && d < 8 && m < 8) d += 8 - (d > 4 ? 4 : 0);
        if (d > 12) d = 12;
        t16(s, 0x4400u | op << 8 | (d >> 3) << 7 | m << 3 | (d & 7));
        break;
    }
    case 6: t16(s, 0xb200u | rn_(4) << 6 | rm << 3 | rd); break;                 // SXTH, SXTB, UXTH, UXTB
    case 7: t16(s, 0xb000u | coin() << 7 | rn_(128)); break;                    // ADD, SUB SP, SP, #imm7 << 2
    default: { // REV, REV16, REVSH
        static const unsigned o[3] = {0, 1, 3};
        t16(s, 0xba00u | o[rn_(3)] << 6 | rm << 3 | rd);
        break;
    }
    }
}

// T32 32-bit data processing and multiplies.
static void t32_alu(Snip *s) {
    unsigned rd = reg(), rn = reg(), rm = reg(), ra = reg();
    switch (rn_(9)) {
    case 0: { // modified immediate
        static const unsigned ops[10] = {0, 1, 2, 3, 4, 8, 10, 11, 13, 14};
        unsigned op = ops[rn_(10)], sf = coin(), d = rd, n = rn;
        if (sf && (op == 0 || op == 4 || op == 8 || op == 13) && coin()) d = 15;
        if ((op == 2 || op == 3) && coin()) n = 15;
        t32(s, 0xf000u | coin() << 10 | op << 5 | sf << 4 | n, rn_(8) << 12 | d << 8 | rn_(256));
        break;
    }
    case 1: { // shifted register
        static const unsigned ops[10] = {0, 1, 2, 3, 4, 8, 10, 11, 13, 14};
        unsigned op = ops[rn_(10)], sf = coin(), d = rd, n = rn;
        if (sf && (op == 0 || op == 4 || op == 8 || op == 13) && coin()) d = 15;
        if ((op == 2 || op == 3) && coin()) n = 15;
        t32(s, 0xea00u | op << 5 | sf << 4 | n, rn_(8) << 12 | d << 8 | rn_(4) << 6 | rn_(4) << 4 | rm);
        break;
    }
    case 2: { // plain binary immediate
        switch (rn_(7)) {
        case 0: t32(s, 0xf200u | coin() << 10 | (coin() ? 0xa0 : 0) | (rn_(10) ? rn : 15), rn_(8) << 12 | rd << 8 | rn_(256)); break; // ADDW, SUBW, ADR
        case 1: t32(s, 0xf240u | coin() << 10 | coin() << 7 | rn_(16), rn_(8) << 12 | rd << 8 | rn_(256)); break; // MOVW, MOVT
        case 2: { // SSAT, USAT (sh, imm)
            unsigned sh = coin(), imm = rn_(32);
            if (sh && !imm) imm = 1;
            t32(s, 0xf300u | coin() << 7 | sh << 5 | rn, (imm >> 2) << 12 | rd << 8 | (imm & 3) << 6 | rn_(32));
            break;
        }
        case 3: t32(s, 0xf320u | coin() << 7 | rn, rd << 8 | rn_(16)); break; // SSAT16, USAT16
        case 4: { // SBFX, UBFX
            unsigned lsb = rn_(32), w = rn_(32 - lsb);
            t32(s, 0xf340u | coin() << 7 | rn, (lsb >> 2) << 12 | rd << 8 | (lsb & 3) << 6 | w);
            break;
        }
        default: { // BFI, BFC
            unsigned lsb = rn_(32), msb = lsb + rn_(32 - lsb);
            t32(s, 0xf360u | (coin() ? 15 : rn), (lsb >> 2) << 12 | rd << 8 | (lsb & 3) << 6 | msb);
            break;
        }
        }
        break;
    }
    case 3: t32(s, 0xfa00u | rn_(4) << 5 | coin() << 4 | rn, 0xf000u | rd << 8 | rm); break; // shifts by register
    case 4: { // extends with rotation (and add)
        static const unsigned o[6] = {0, 1, 2, 3, 4, 5};
        t32(s, 0xfa00u | o[rn_(6)] << 4 | (coin() ? 15 : rn), 0xf080u | rd << 8 | rn_(4) << 4 | rm);
        break;
    }
    case 5: { // parallel add/subtract, misc
        if (coin()) {
            static const unsigned op1[6] = {0, 1, 2, 4, 5, 6}, op2[6] = {0, 1, 2, 4, 5, 6};
            t32(s, 0xfa80u | op1[rn_(6)] << 4 | rn, 0xf000u | rd << 8 | op2[rn_(6)] << 4 | rm);
        } else {
            static const struct { unsigned a, b; } m[10] = {{0, 0}, {0, 1}, {0, 2}, {0, 3}, {1, 0}, {1, 1}, {1, 2}, {1, 3}, {2, 0}, {3, 0}};
            unsigned i = rn_(10), n = m[i].a == 1 || m[i].a == 3 ? rm : rn;
            t32(s, 0xfa80u | 1u << 7 | m[i].a << 4 | n, 0xf080u | rd << 8 | m[i].b << 4 | rm);
        }
        break;
    }
    case 6: { // multiply and accumulate family
        unsigned op1 = rn_(8), op2 = 0;
        if (op1 == 0) op2 = rn_(2);
        else if (op1 == 1) op2 = rn_(4);
        else if (op1 != 7) op2 = rn_(2);
        unsigned a = (op1 == 6 || coin()) ? ra : 15;
        t32(s, 0xfb00u | op1 << 4 | rn, a << 12 | rd << 8 | op2 << 4 | rm);
        break;
    }
    default: { // long multiply, divide
        unsigned hi = reg();
        while (hi == ra) hi = reg();
        static const struct { unsigned op1, op2; } m[10] = {{0, 0}, {2, 0}, {4, 0}, {6, 0}, {6, 6}, {4, 8}, {4, 11}, {4, 12}, {5, 13}, {1, 15}};
        unsigned i = rn_(11);
        if (i == 10) t32(s, 0xfbb0u | rn, 0xf000u | hi << 8 | 0xf0u | rm); // UDIV
        else if (i == 9) t32(s, 0xfb90u | rn, 0xf000u | hi << 8 | 0xf0u | rm); // SDIV
        else t32(s, 0xfb80u | m[i].op1 << 4 | rn, ra << 12 | hi << 8 | m[i].op2 << 4 | rm);
        break;
    }
    }
}

// excl: exclusives as well (not in IT blocks: there an earlier instruction may make a base an
// address no page holds, and qemu checks the monitor before the address, which the architecture
// leaves to the implementation).
static void t32_mem(Snip *s, int excl) {
    unsigned rt = reg(), rn = reg(), rm = reg();
    while (rn == rt) rn = reg();
    while (rm == rn || rm == rt) rm = reg();
    set_base(rn, coin());
    cur->in.r[rm] = rn_(32);
    switch (rn_(excl ? 5 : 4)) {
    case 0: { // 16-bit forms (low registers)
        rt &= 7, rn = 8 + 0, rn = low();
        while (rn == rt) rn = low();
        rm = low();
        while (rm == rn || rm == rt) rm = low();
        set_base(rn, 1);
        cur->in.r[rm] = rn_(32);
        switch (rn_(4)) {
        case 0: t16(s, 0x5000u | rn_(8) << 9 | rm << 6 | rn << 3 | rt); break;
        case 1: t16(s, 0x6000u | rn_(4) << 11 | rn_(32) << 6 | rn << 3 | rt); break;
        case 2: t16(s, 0x8000u | coin() << 11 | rn_(32) << 6 | rn << 3 | rt); break;
        default: t16(s, 0x9000u | coin() << 11 | rt << 8 | rn_(64)); break; // SP relative
        }
        break;
    }
    case 1: { // 32-bit loads and stores: imm12, imm8 (P U W), register
        static const uint32_t st[3] = {0xf800u, 0xf820u, 0xf840u};
        static const uint32_t ld[5] = {0xf810u, 0xf830u, 0xf850u, 0xf910u, 0xf930u};
        uint32_t hw1 = coin() ? st[rn_(3)] : ld[rn_(5)];
        switch (rn_(3)) {
        case 0: t32(s, hw1 | 0x80u | rn, rt << 12 | rn_(256)); break;
        case 1: {
            unsigned p = coin(), w = p ? coin() : 1;
            t32(s, hw1 | rn, rt << 12 | 0x800u | p << 10 | coin() << 9 | w << 8 | rn_(128));
            break;
        }
        default: t32(s, hw1 | rn, rt << 12 | rn_(4) << 4 | rm); break;
        }
        break;
    }
    case 2: { // LDRD, STRD
        unsigned rt2 = reg();
        while (rt2 == rt || rt2 == rn) rt2 = reg();
        set_base(rn, 1);
        unsigned p = coin(), w = p ? coin() : 1;
        t32(s, 0xe840u | p << 8 | coin() << 7 | w << 5 | coin() << 4 | rn, rt << 12 | rt2 << 8 | rn_(32));
        break;
    }
    case 3: { // LDM, STM, PUSH, POP
        unsigned w = coin(), l = coin();
        uint32_t list = rnd() & 0x1fffu;
        if (w) list &= ~(1u << rn);
        if (__builtin_popcount(list) < 2) list |= 3u << (rn == 0 ? 1 : 0), list &= ~(w ? 1u << rn : 0);
        if (__builtin_popcount(list) < 2) list = 0x0c00u;
        set_base(rn, 1);
        if (rn_(4) == 0) { // PUSH, POP (16-bit)
            t16(s, (l ? 0xbc00u : 0xb400u) | (list & 0xffu));
            if (!(list & 0xffu)) s->len -= 2, t16(s, l ? 0xbc01u : 0xb401u);
        } else {
            t32(s, (coin() ? 0xe880u : 0xe900u) | w << 5 | l << 4 | rn, list);
        }
        break;
    }
    default: { // exclusives
        unsigned rd = reg();
        while (rd == rn || rd == rt) rd = reg();
        set_base(rn, 1);
        unsigned sz = rn_(3); // byte, halfword, word
        if (coin()) {
            if (sz == 2) t32(s, 0xe850u | rn, rt << 12 | 0xf00u);
            else t32(s, 0xe8d0u | rn, rt << 12 | 0xf00u | 0x40u | sz << 4 | 0xf);
        }
        if (rn_(4) == 0) t32(s, 0xf3bfu, 0x8f2fu); // clrex
        if (sz == 2) t32(s, 0xe840u | rn, rt << 12 | rd << 8);
        else t32(s, 0xe8c0u | rn, rt << 12 | 0xf00u | 0x40u | sz << 4 | rd);
        break;
    }
    }
}

static void g_t16(void) {
    Snip s;
    begin("t32 16-bit", 1, &s);
    for (unsigned n = 1 + rn_(4); n--;) t16_alu(&s);
    finish(&s);
}

static void g_t32(void) {
    Snip s;
    begin("t32 32-bit", 1, &s);
    for (unsigned n = 1 + rn_(3); n--;) t32_alu(&s);
    finish(&s);
}

static void g_tmem(void) {
    Snip s;
    begin("t32 load/store", 1, &s);
    t32_mem(&s, 1);
    finish(&s);
}

// An IT block of 1 to 4 instructions of any of the families above, between others.
static void g_it(void) {
    Snip s;
    begin("t32 it block", 1, &s);
    if (coin()) t16_alu(&s);
    unsigned first = rn_(14), mask = 1 + rn_(15), n = 4 - (unsigned)__builtin_ctz(mask);
    if (first == 14) mask = 8, n = 1;
    t16(&s, 0xbf00u | first << 4 | mask);
    for (unsigned i = 0; i < n; ++i) {
        unsigned k = rn_(3);
        if (k == 0) t16_alu(&s);
        else if (k == 1) t32_alu(&s);
        else t32_mem(&s, 0);
    }
    if (coin()) t16_alu(&s);
    finish(&s);
}

static void g_tbranch(void) {
    Snip s;
    begin("t32 branches", 1, &s);
    unsigned ra = low(), rb = low(), rc = low();
    t16(&s, 0x4280u | rb << 3 | ra); // cmp ra, rb
    switch (rn_(8)) {
    case 0: // b<c> (16-bit) over one instruction
        t16(&s, 0xd000u | rn_(14) << 8 | 0); // to +4
        t16(&s, 0x3001u | rc << 8);          // adds rc, #1
        break;
    case 1: // b<c>.w over one instruction
        t32(&s, 0xf000u | rn_(14) << 6, 0x8000u | 1); // to +6 ... +4 + 2
        t16(&s, 0x3001u | rc << 8);
        break;
    case 2: // it; b at its end
        t16(&s, 0xbf00u | rn_(14) << 4 | 8);
        t16(&s, 0xe000u);           // b +4
        t16(&s, 0x3001u | rc << 8);
        break;
    case 3: // cbz, cbnz
        t16(&s, 0xb100u | coin() << 11 | ra);   // to +4
        t16(&s, 0x3001u | rc << 8);
        break;
    case 4: { // bl to a function, which returns with bx lr
        t32(&s, 0xf000u, 0xf800u | 1);  // bl +6: over the b
        t16(&s, 0xe001u);               // b +6: past the function
        t16(&s, 0x3005u | rc << 8);     // adds rc, #5
        t16(&s, 0x4770u);               // bx lr
        break;
    }
    case 5: { // tbb, tbh: a table in the data page
        unsigned rt = 8 + rn_(5), idx = low();
        cur->in.r[rt] = A32_DATA_BASE + 0x100;
        cur->in.r[idx] = rn_(4);
        int h = coin();
        for (unsigned i = 0; i < 4; ++i) { // entries 0..3 jump over 0..3 instructions
            if (h) cur->in.data[0x100 + 2 * i] = (unsigned char)i, cur->in.data[0x101 + 2 * i] = 0;
            else cur->in.data[0x100 + i] = (unsigned char)i;
        }
        t32(&s, 0xe8d0u | rt, 0xf000u | (unsigned)h << 4 | idx);
        for (unsigned i = 0; i < 3; ++i) t16(&s, 0x3001u | rc << 8);
        break;
    }
    case 6: { // blx to A32 and back
        while (here(&s) & 2) t16(&s, 0xbf00u);
        t32(&s, 0xf000u, 0xe800u | 2); // blx: to Align(pc, 4) + 4
        t16(&s, 0xe004u);              // b: past the A32 code
        t16(&s, 0xbf00u);
        a32(&s, 0xe2800003u | rc << 16 | rc << 12); // add rc, rc, #3
        a32(&s, 0xe12fff1eu);                       // bx lr
        break;
    }
    default: { // pop {pc} after push {lr} and bl, in a function
        t32(&s, 0xf000u, 0xf800u | 1); // bl +6
        t16(&s, 0xe001u);              // b +6
        t16(&s, 0xb500u);              // push {lr}
        t16(&s, 0xbd00u);              // pop {pc}
        break;
    }
    }
    finish(&s);
}

static void g_t32_hand(void) {
    Snip s;
    begin("t32 pc read", 1, &s);
    t16(&s, 0x4678u);          // mov r0, pc: +4
    t16(&s, 0xa101u);          // adr r1, #4: Align(pc, 4) + 4
    t32(&s, 0xf20f, 0x0204u);  // addw r2, pc, #4 (adr.w)
    t16(&s, 0x4b00u);          // ldr r3, [pc, #0]
    t16(&s, 0x447cu);          // add r4, pc
    t16(&s, 0xbf00u);
    finish(&s);
    begin("t32 mid-IT fault", 1, &s);
    t16(&s, 0xbf0cu); // ite eq ... (mask 1100: then, else)
    t16(&s, 0x6800u); // ldreq r0, [r0]: may fault mid-IT
    t16(&s, 0x6809u); // ldrne r1, [r1]
    finish(&s);
    cur->in.r[0] = 0x1000, cur->in.r[1] = 0x2000;
    begin("t32 bkpt", 1, &s);
    t16(&s, 0x3001u);
    t16(&s, 0xbe07u); // bkpt #7
    finish(&s);
    begin("t32 udf", 1, &s);
    t16(&s, 0x3001u);
    t16(&s, 0xde12u); // udf #0x12
    finish(&s);
    begin("t32 vfp", 1, &s);
    t16(&s, 0x3001u);
    t32(&s, 0xee30u, 0x0a01u); // vadd.f32 s0, s0, s2
    finish(&s);
    begin("t32 mrs msr", 1, &s);
    t32(&s, 0xf3efu, 0x8000u); // mrs r0, apsr
    t32(&s, 0xf381u, 0x8c00u); // msr apsr_nzcvqg, r1
    t32(&s, 0xf3efu, 0x8200u); // mrs r2, apsr
    finish(&s);
    begin("t32 tls", 1, &s);
    t32(&s, 0xee1du, 0x0f50u); // mrc p15, 0, r0, c13, c0, 2
    finish(&s);
}

// ---- VFP and Advanced SIMD generators --------------------------------------------------------------
// Words of each space with random fields (so also the UNDEFINED ones), D0..D31 of floating-point
// values that matter (zeros, infinities, quiet and signalling NaNs, subnormals, the limits of the
// conversions, halves) and random bits, and FPSCR in random modes: the rounding, FZ, DN, AHP, and
// random NZCV, QC and cumulative flags. Neither encoding has short vectors (FPSCR.Len, Stride 0).
// What qemu-arm -cpu max has and this CPU does not (FEAT_FP16, FEAT_RDM, FEAT_BF16, FEAT_JSCVT:
// lift.h's hwcaps) is left out: not_here.

static uint32_t f32_value(void) {
    static const uint32_t special[] = {
        0,           0x80000000u, 0x3f800000u, 0xbf800000u, 0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00001u,
        0x7f800001u, 0x7fa00000u, 0xffbfffffu, 0x00000001u, 0x807fffffu, 0x00800000u, 0x80800000u, 0x7f7fffffu,
        0x4f000000u, 0xcf000000u, 0x4effffffu, 0x4f800000u, 0x3f000000u, 0x3fc00000u, 0x40200000u, 0xbfc00000u,
        0x4b000000u, 0x3effffffu, 0x477fe000u, 0x477ff000u, 0x47800000u, 0x33800000u, 0x38800000u, 0x387fc000u,
        0xc7000000u, 0x46fffe00u, 0x3f7fffffu, 0x3f800001u};
    switch (rn_(4)) {
    case 0: case 1: return special[rn_(sizeof special / sizeof special[0])];
    case 2: {
        float f = (float)((int)rn_(2000) - 1000) / (float)(1u << rn_(8));
        uint32_t v;
        memcpy(&v, &f, 4);
        return v;
    }
    default: return rnd();
    }
}

static uint64_t f64_value(void) {
    static const uint64_t special[] = {
        0,
        UINT64_C(0x8000000000000000), UINT64_C(0x3ff0000000000000), UINT64_C(0xbff0000000000000),
        UINT64_C(0x7ff0000000000000), UINT64_C(0xfff0000000000000), UINT64_C(0x7ff8000000000000),
        UINT64_C(0xfff8000000000001), UINT64_C(0x7ff0000000000001), UINT64_C(0x7ff4000000000000),
        UINT64_C(0x0000000000000001), UINT64_C(0x800fffffffffffff), UINT64_C(0x0010000000000000),
        UINT64_C(0x7fefffffffffffff), UINT64_C(0x41e0000000000000), UINT64_C(0xc1e0000000000000),
        UINT64_C(0x41dfffffffc00000), UINT64_C(0x41efffffffe00000), UINT64_C(0x41f0000000000000),
        UINT64_C(0xc1e0000000200000), UINT64_C(0x3fe0000000000000), UINT64_C(0x3ff8000000000000),
        UINT64_C(0x4004000000000000), UINT64_C(0x4330000000000000), UINT64_C(0x47efffffe0000000),
        UINT64_C(0x47efffffffffffff), UINT64_C(0x3810000000000000), UINT64_C(0x380fffffffffffff),
        UINT64_C(0x36a0000000000000), UINT64_C(0x40effc0000000000), UINT64_C(0x3e70000000000000),
        UINT64_C(0x3fefffffffffffff)};
    switch (rn_(4)) {
    case 0: case 1: return special[rn_(sizeof special / sizeof special[0])];
    case 2: {
        double f = (double)((int)rn_(2000) - 1000) / (double)(1u << rn_(8));
        uint64_t v;
        memcpy(&v, &f, 8);
        return v;
    }
    default: return (uint64_t)rnd() << 32 | rnd();
    }
}

static uint64_t d_value(void) {
    switch (rn_(5)) {
    case 0: case 1: return f64_value();
    case 2: case 3: return f32_value() | (uint64_t)f32_value() << 32;
    default: return (uint64_t)value() << 32 | value();
    }
}

enum { FPSCR_LEN_STRIDE = 0x00370000u };
static uint32_t fpscr_value(void) {
    uint32_t v = rnd() & 0xf800009fu; // NZCV, QC, the cumulative flags
    if (rn_(3) == 0) v &= 0xf8000000u;
    v |= rn_(4) << 22;           // RMode
    if (coin()) v |= 1u << 24;   // FZ
    if (coin()) v |= 1u << 25;   // DN
    if (!rn_(4)) v |= 1u << 26;  // AHP
    if (!rn_(8)) v |= 1u << 19;  // FZ16
    return v;
}

static void begin_fp(const char *name, int thumb, Snip *s) {
    begin(name, thumb, s);
    for (int i = 0; i < 32; ++i) cur->in.d[i] = d_value();
    cur->in.fpscr = fpscr_value();
}

// An A32 word of cond 1110 or 1111 as T32 (111x 1111 .... and the like have the same fields).
static void emit_vfp(Snip *s, uint32_t w) {
    if (s->thumb) t32(s, w >> 16, w & 0xffffu);
    else a32(s, w);
}
static void emit_neon(Snip *s, uint32_t w) {
    if (!s->thumb) a32(s, w);
    else if ((w >> 25) == 0x79) t32(s, 0xef00u | ((w >> 24) & 1u) << 12 | ((w >> 16) & 0xffu), w & 0xffffu);
    else t32(s, 0xf900u | ((w >> 16) & 0xffu), w & 0xffffu);
}

// What qemu-arm -cpu max executes and this CPU does not have (the front end's a32_unimplemented):
// half precision (FEAT_FP16), VQRDMLAH/VQRDMLSH (FEAT_RDM), VCVT.BF16.F32 (FEAT_BF16), VJCVT
// (FEAT_JSCVT), VINS/VMOVX (FEAT_FP16).
static int not_here(uint32_t w) {
    unsigned u = (w >> 24) & 1u, b4 = (w >> 4) & 1u, a = (w >> 8) & 15u, size = (w >> 20) & 3u;
    // VTRN, VUZP, VZIP with Vd == Vm: UNKNOWN (qemu-arm swaps the 32-bit elements of a Q register).
    if ((w & 0xffb30810u) == 0xf3b20000u && ((w >> 7) & 15u) >= 1 && ((w >> 7) & 15u) <= 3 &&
        (((w >> 18) & 16u) | ((w >> 12) & 15u)) == (((w >> 1) & 16u) | (w & 15u)))
        return 1;
    if ((w >> 25) == 0x79) { // Advanced SIMD data processing
        if (!((w >> 23) & 1u)) {
            if (a > 12 || (a == 12 && b4)) return (size & 1u) || (a == 12 && u);
            return a == 11 && b4 && u;
        }
        if (b4) return (((w >> 7) & 1u) || ((w >> 19) & 7u)) && (a == 12 || a == 13);
        if (size != 3) return ((w >> 6) & 1u) && (a >= 14 || ((a == 1 || a == 5 || a == 9) && size == 1));
        if (!u || ((w >> 11) & 1u)) return 0;
        unsigned opc1 = (w >> 16) & 3u, opc = (w >> 7) & 15u, sz = (w >> 18) & 3u;
        if (opc1 == 1) return (opc & 8u) && sz == 1;
        if (opc1 == 2) return sz == 1 && opc >= 8 && (opc != 12 || ((w >> 6) & 1u)) && opc != 14;
        return opc1 == 3 && sz == 1;
    }
    if ((w & 0x0fbf0fd0u) == 0x0eb90bc0u) return 1;   // VJCVT
    // VCVT between floating and fixed point with fewer than 0 fraction bits: UNPREDICTABLE, where
    // qemu-arm computes something and the front end has it UNDEFINED.
    if ((w & 0x0fba0e50u) == 0x0eba0a40u && (((w & 0xfu) << 1 | ((w >> 5) & 1u)) > (((w >> 7) & 1u) ? 32u : 16u)))
        return 1;
    if ((w & 0xffbf0f50u) == 0xfeb00a40u) return 1;   // VMOVX, VINS
    return 0;
}

static uint32_t vfp_word(Snip *s, unsigned c) {
    uint32_t w;
    for (;;) {
        unsigned k = rn_(20);
        if (k < 8) { // data processing
            w = c << 28 | 0x0e000a00u | (rnd() & 0x00fff1efu);
            if (rn_(3)) w |= 1u << 6; // the two-register forms and VMOV with Vm, more than VMOV immediate
            if (!rn_(3)) w |= 0x00b00040u; // opc1 1x11: VMOV, VABS, VNEG, VSQRT, VCMP, VCVT, VRINT (1 in 64 else)
        } else if (k < 10) { // VSEL, VMAXNM, VMINNM, VRINT{A,N,P,M}, VCVT{A,N,P,M}
            w = 0xfe000a00u | (rnd() & 0x00fff1efu);
            if (coin()) w = (w & ~0x003c0000u) | (0x38u | rn_(8)) << 16 | 1u << 23 | 1u << 6;
        } else if (k < 14) { // 8, 16 and 32-bit transfers
            unsigned rt = coin() ? reg() : low();
            w = c << 28 | 0x0e000a10u | rt << 12 | (rnd() & 0x00ef01e0u);
            switch (rn_(4)) {
            case 0: w &= ~0x00e00160u; break;                                         // VMOV Sn <-> Rt
            case 1: w = (w & ~0x000f0000u & ~0x00000160u) | 0x00e10000u;              // VMRS, VMSR FPSCR
                if (((w >> 20) & 1u) && coin()) w |= 0xf000u;                         // VMRS APSR_nzcv
                if (!rn_(8)) w ^= rn_(16) << 16;                                      // the others
                if (!((w >> 20) & 1u)) cur->in.r[rt] &= ~FPSCR_LEN_STRIDE;
                break;
            default: w |= 1u << 8; break;                                             // scalars, VDUP
            }
            if (!rn_(16)) w |= rnd() & 0xfu;
        } else if (k < 16) { // VMOV between two core registers and D or two S
            unsigned rt = reg(), rt2 = reg();
            w = c << 28 | 0x0c400a10u | (rnd() & 0x001001efu) | rt2 << 16 | rt << 12;
            if (rn_(8)) w &= ~0xc0u;
        } else { // VLDR, VSTR, VLDM, VSTM, VPUSH, VPOP
            unsigned rn = rn_(9) ? reg() : rn_(2) ? 13u : 15u, dbl = coin(), p, u, wb, imm8;
            unsigned vd = rn_(32), count = 1 + rn_(dbl ? 16 : 32);
            unsigned words = dbl ? 2 * count + (rn_(8) == 0) : count; // an odd count: FLDMX, FSTMX
            switch (rn_(5)) {
            case 0: case 1: p = 1, u = coin(), wb = 0, imm8 = rn_(16); break; // VLDR, VSTR
            case 2: p = 0, u = 1, wb = coin(), imm8 = words; break;             // VLDMIA, VSTMIA, VPOP
            case 3: p = 1, u = 0, wb = 1, imm8 = words; break;                  // VLDMDB, VSTMDB, VPUSH
            default: p = coin(), u = !p || coin(), wb = coin(), imm8 = rn_(256); break; // (P, U 0, 0: 64-bit VMOV)
            }
            // Based on the PC only a load: a store there writes over the end stub, which qemu then runs.
            unsigned l = rn == 15 || coin();
            w = c << 28 | 0x0c000a00u | p << 24 | u << 23 | (vd & 1u) << 22 | wb << 21 | l << 20 | rn << 16 |
                (vd >> 1) << 12 | dbl << 8 | imm8;
            if (rn != 15) set_base(rn, rn_(16) != 0);
            if (rn == 13) cur->in.r[13] = A32_DATA_BASE + 0x200;
        }
        if (s->thumb) w = (w & 0x0fffffffu) | ((w >> 28) == 15 ? 0xf0000000u : 0xe0000000u);
        if (!not_here(w)) return w;
    }
}

static void g_vfp(int thumb) {
    Snip s;
    begin_fp(thumb ? "t32 vfp" : "a32 vfp", thumb, &s);
    unsigned n = 1 + rn_(3);
    for (unsigned i = 0; i < n; ++i) {
        unsigned c = thumb ? (rn_(3) ? 14u : rn_(14)) : cond();
        uint32_t w = vfp_word(&s, c);
        if (thumb && c != 14 && (w >> 28) != 15) t16(&s, 0xbf08u | c << 4); // it <c>
        emit_vfp(&s, w);
    }
    finish(&s);
}

// VFP arithmetic where a back end may run it as the host's own instructions (IrSimdCall, ir.h): FPSCR
// rounds to nearest without FZ or DN and has IXC set already, and the operands are mostly of moderate
// magnitude (random fractions, small integers and halves), with a value of f32_value's or
// f64_value's now and then, so that most results are ordinary and some are not.
static uint32_t f32_plain(void) {
    if (!rn_(8)) return f32_value();
    if (!rn_(4)) {
        float f = (float)((int)rn_(2000) - 1000) / (float)(1u << rn_(8));
        uint32_t v;
        memcpy(&v, &f, 4);
        return v;
    }
    return (uint32_t)coin() << 31 | (120u + rn_(16)) << 23 | (rnd() & 0x7fffffu);
}
static uint64_t f64_plain(void) {
    if (!rn_(8)) return f64_value();
    if (!rn_(4)) {
        double f = (double)((int)rn_(2000) - 1000) / (double)(1u << rn_(8));
        uint64_t v;
        memcpy(&v, &f, 8);
        return v;
    }
    return (uint64_t)coin() << 63 | (uint64_t)(1016u + rn_(16)) << 52 | ((uint64_t)(rnd() & 0xfffffu) << 32 | rnd());
}
static void g_vfp_plain(int thumb) {
    Snip s;
    begin(thumb ? "t32 vfp plain" : "a32 vfp plain", thumb, &s);
    for (int i = 0; i < 32; ++i) cur->in.d[i] = coin() ? f64_plain() : f32_plain() | (uint64_t)f32_plain() << 32;
    cur->in.fpscr = (rnd() & 0xf800008fu) | 0x10u;
    unsigned n = 1 + rn_(3);
    for (unsigned i = 0; i < n; ++i) {
        uint32_t w;
        do {
            if (rn_(5)) { // data processing, as vfp_word's
                w = 0xee000a00u | (rnd() & 0x00fff1efu);
                if (rn_(3)) w |= 1u << 6;
                if (!rn_(3)) w |= 0x00b00040u;
            } else { // VSEL, VMAXNM, VMINNM, VRINT{A,N,P,M}, VCVT{A,N,P,M}
                w = 0xfe000a00u | (rnd() & 0x00fff1efu);
                if (coin()) w = (w & ~0x003c0000u) | (0x38u | rn_(8)) << 16 | 1u << 23 | 1u << 6;
            }
        } while (not_here(w));
        emit_vfp(&s, w);
    }
    finish(&s);
}

static uint32_t neon_word(void) {
    uint32_t w;
    do {
        switch (rn_(8)) {
        case 0: case 1: w = 0xf3b00000u | (rnd() & 0x004ff7efu); break;          // two registers, misc
        case 2: w = 0xf3b00800u | (rnd() & 0x004ff3efu); break;                  // VTBL, VTBX, VDUP
        case 3: w = 0xf2800010u | (rnd() & 0x017fffefu); break;                  // shifts, modified immediates
        default: w = 0xf2000000u | (rnd() & 0x01ffffffu); break;
        }
    } while (not_here(w));
    return w;
}

static void g_neon(int thumb) {
    Snip s;
    begin_fp(thumb ? "t32 neon" : "a32 neon", thumb, &s);
    unsigned n = 1 + rn_(3);
    for (unsigned i = 0; i < n; ++i) emit_neon(&s, neon_word());
    finish(&s);
}

// CRC32{B,H,W} and CRC32C{B,H,W} (sz 3 among them: UNDEFINED).
static void g_crc32(int thumb) {
    Snip s;
    begin(thumb ? "t32 crc32" : "a32 crc32", thumb, &s);
    for (unsigned i = 0, n = 1 + rn_(3); i < n; ++i) {
        unsigned rd = reg(), rn = reg(), rm = reg(), sz = rn_(8) ? rn_(3) : 3u, c = coin();
        if (thumb) t32(&s, 0xfac0u | c << 4 | rn, 0xf080u | rd << 8 | sz << 4 | rm);
        else a32(&s, A(cond(), 0x01000040u | sz << 21 | rn << 16 | rd << 12 | c << 9 | rm));
    }
    finish(&s);
}

static void g_neon_ls(int thumb) {
    Snip s;
    begin_fp(thumb ? "t32 neon load/store" : "a32 neon load/store", thumb, &s);
    unsigned n = 1 + rn_(2), bases[2], rn = 0, rm = 0;
    for (unsigned i = 0; i < n; ++i) {
        do rn = reg(); while (i && (rn == rm || rn == bases[0]));
        do rm = rn_(3) == 0 ? 15u : rn_(2) ? 13u : reg(); while (rm == rn || (i && rm == bases[0]));
        bases[i] = rn;
        uint32_t w = 0xf4000000u | (rnd() & 0x00a0fff0u) | rn << 16 | rm;
        if (!thumb && !rn_(32)) w |= 1u << 20; // A32's unallocated memory hints
        if (rm != 13 && rm != 15) cur->in.r[rm] = rn_(64) - 32;
        emit_neon(&s, w);
    }
    // Aligned to 32 bytes, or not: but not to 16 alone, where qemu-arm takes a 32-byte alignment for 16
    // (its pow2_align: TCG has no MO_ALIGN_32) and the front end faults.
    for (unsigned i = 0; i < n; ++i) {
        unsigned off = rn_(8) ? 0u : rn_(32);
        cur->in.r[bases[i]] = A32_DATA_BASE + 0x100 + 32 * rn_(8) + (off == 16 ? 20u : off);
    }
    finish(&s);
}

// ---- Running a case here --------------------------------------------------------------------------

typedef struct Mem {
    unsigned char code[A32_PAGE], data[A32_PAGE];
    uint32_t fetch_lo, fetch_hi;
    int code_written; // the case stored to its code page: under qemu perhaps over its end stub
} Mem;

static unsigned char *mem_at(Mem *m, uint64_t addr, size_t size) {
    if (addr >= A32_CODE_BASE && addr + size <= A32_CODE_BASE + A32_PAGE) return m->code + (addr - A32_CODE_BASE);
    if (addr >= A32_DATA_BASE && addr + size <= A32_DATA_BASE + A32_PAGE) return m->data + (addr - A32_DATA_BASE);
    return NULL;
}
static int mem_read(void *ctx, uint64_t addr, void *out, size_t size) {
    unsigned char *p = mem_at(ctx, addr, size);
    if (!p) return IR_FAULT_MAPERR;
    memcpy(out, p, size);
    return 0;
}
static int mem_write(void *ctx, uint64_t addr, const void *in, size_t size) {
    unsigned char *p = mem_at(ctx, addr, size);
    if (!p) return IR_FAULT_MAPERR;
    if (addr < A32_DATA_BASE) ((Mem *)ctx)->code_written = 1;
    memcpy(p, in, size);
    return 0;
}
// The code the lifter sees: the snippet only, so that a block stops where it ends.
static size_t fetch(void *ctx, uint64_t pc, unsigned char *buf, size_t max) {
    Mem *m = ctx;
    if (pc < m->fetch_lo || pc >= m->fetch_hi) return 0;
    size_t n = m->fetch_hi - pc < max ? (size_t)(m->fetch_hi - pc) : max;
    memcpy(buf, m->code + (pc - A32_CODE_BASE), n);
    return n;
}

// ---- Movable blocks ------------------------------------------------------------------------------

// The same code lifted MOVED bytes further must give the same block, with every address in it moved
// by as much and nothing else changed (IrBlock.relocatable), and one that a back end can make to run
// anywhere (ir_block_movable) unless it reports an address it could not fetch: a translation of the
// one is used for the other (refactor/30-persistent-translations.md, section 13).
enum { MOVED = 0x7000000 };
static unsigned moved_blocks;

static size_t fetch_moved(void *ctx, uint64_t pc, unsigned char *buf, size_t max) {
    return fetch(ctx, pc - MOVED, buf, max);
}

static int moves(const IrBlock *b, Mem *mem, const AArch64LiftOptions *opt, char *why, size_t cap) {
    static IrBlock m;
    if (!m.guest) ir_block_init(&m, &aarch32_ir_guest);
    AArch64LiftSource src = {.ctx = mem, .fetch = fetch_moved};
    if (aarch32_lift_block(&m, b->pc + MOVED, &src, opt)) return snprintf(why, cap, "moved: lift failed"), 0;
    int fetch_trap = b->term.kind == IR_TERM_TRAP && b->term.trap == IR_TRAP_FETCH;
    if (!b->relocatable || (!fetch_trap && !ir_block_movable(b))) return snprintf(why, cap, "not movable"), 0;
    if (m.nops != b->nops || m.ninsns != b->ninsns || m.nranges != b->nranges)
        return snprintf(why, cap, "moved: another shape"), 0;
    for (uint32_t i = 0; i < b->ninsns; ++i)
        if (m.insn_pc[i] != b->insn_pc[i] + MOVED) return snprintf(why, cap, "moved: insn_pc %u", i), 0;
    for (uint32_t i = 0; i < b->nranges; ++i)
        if (m.ranges[i].pc != b->ranges[i].pc + MOVED || m.ranges[i].len != b->ranges[i].len)
            return snprintf(why, cap, "moved: range %u", i), 0;
    for (uint32_t i = 0; i < b->nops; ++i) {
        const IrOp *x = &b->ops[i], *y = &m.ops[i];
        int address = ir_is_const_pc(x) || (x->op == IR_EXIT_IF && x->aux == IR_TRAP_NONE);
        if (x->op != y->op || x->ty != y->ty || x->sty != y->sty || x->aux != y->aux || x->insn != y->insn ||
            x->a != y->a || x->b != y->b || x->c != y->c || x->flags != y->flags ||
            y->imm != x->imm + (address ? MOVED : 0))
            return snprintf(why, cap, "moved: op %u (%s)", i, ir_opcode_name((IrOpcode)x->op)), 0;
    }
    const IrTerm *t = &b->term, *u = &m.term;
    int direct = t->kind != IR_TERM_JUMP_IND, other = t->kind == IR_TERM_BRANCH || t->hint == IR_HINT_CALL;
    if (t->kind != u->kind || t->hint != u->hint || t->trap != u->trap || t->cond != u->cond || t->target != u->target ||
        (direct && u->pc != t->pc + MOVED) || (other && u->pc_false != t->pc_false + MOVED) ||
        u->info != t->info + (fetch_trap ? MOVED : 0))
        return snprintf(why, cap, "moved: the end"), 0;
    ++moved_blocks;
    return 1;
}

// MODE_SINGLE lifts one instruction a block, so that blocks start inside IT blocks (ITSTATE in
// the key) and after every instruction that does not end one.
enum { MODE_INTERP, MODE_INTERP_RAW, MODE_JIT, MODE_SINGLE, MODES };
static const char *const mode_name[MODES] = {"interp", "interp (not optimized)", "x86-64 jit", "one instruction a block"};

static unsigned char *jit_code;
enum { JIT_BYTES = 1 << 20 };
static unsigned failures, compared, jit_blocks, lifted;
static int verbose;

typedef struct Outcome {
    uint32_t signo, pc, cpsr, r[15], fpscr;
    uint64_t d[32];
    uint64_t fault; // SIGSEGV of an access: its address
    int code_written;
    unsigned char data[A32_DATA_SIZE];
    char why[96];
} Outcome;

enum { SIGILL_ = 4, SIGTRAP_ = 5, SIGBUS_ = 7, SIGSEGV_ = 11 };

static void run_here(const Case *c, const A32CaseOut *want, int mode, Outcome *o) {
    static Mem mem;
    memset(&mem, 0, sizeof mem);
    memcpy(mem.code, c->in.code, A32_CODE_SIZE);
    memcpy(mem.data, c->in.data, A32_DATA_SIZE);
    mem.fetch_lo = A32_CODE_BASE + SNIPPET;
    mem.fetch_hi = c->end;
    AArch64CpuState s;
    aarch64_cpu_state_init(&s, NULL);
    s.aarch32 = 1;
    for (int i = 0; i < 15; ++i) s.x[i] = c->in.r[i];
    s.n = c->in.apsr >> 31, s.z = (c->in.apsr >> 30) & 1, s.c = (c->in.apsr >> 29) & 1, s.v = (c->in.apsr >> 28) & 1;
    s.q = (c->in.apsr >> 27) & 1, s.ge = (c->in.apsr >> 16) & 0xf;
    s.fpcr = c->in.fpscr & 0x07ff0000u, s.fpsr = c->in.fpscr & 0xf800009fu;
    for (int i = 0; i < 32; ++i) memcpy(s.vreg[i / 2] + 8 * (i % 2), &c->in.d[i], 8);
    s.pc = c->entry_key;
    s.tpidr_el0 = want->tls, s.tpidrro_el0 = want->tls_ro;
    IrMemory m = {.ctx = &mem, .read = mem_read, .write = mem_write};
    AArch64LiftSource src = {.ctx = &mem, .fetch = fetch};
    AArch64LiftOptions opt = {.no_optimize = mode == MODE_INTERP_RAW, .max_insns = mode == MODE_SINGLE ? 1u : 0u};
    static IrInterp in;
    static int ready;
    static IrBlock b;
    if (!ready) {
        ir_interp_init(&in);
        ir_block_init(&b, &aarch32_ir_guest);
        ready = 1;
    }
    memset(o, 0, sizeof *o);
    unsigned blocks;
    for (blocks = 0; blocks < 256 && s.pc != c->end_key; ++blocks) {
        if (aarch32_lift_block(&b, s.pc, &src, &opt)) {
            snprintf(o->why, sizeof o->why, "lift failed");
            o->signo = 99;
            return;
        }
        ++lifted;
        char why[160];
        if (ir_check(&b, why, sizeof why)) {
            snprintf(o->why, sizeof o->why, "ir_check: %.80s", why);
            o->signo = 99;
            if (verbose) ir_print(&b, stderr);
            return;
        }
        if (!moves(&b, &mem, &opt, o->why, sizeof o->why)) {
            o->signo = 99;
            if (verbose) ir_print(&b, stderr);
            return;
        }
        IrExit e;
        memset(&e, 0, sizeof e);
        if (mode == MODE_JIT) {
            size_t n = 0;
            if (ir_x64_emit(&b, jit_code, JIT_BYTES, &n)) {
                snprintf(o->why, sizeof o->why, "ir_x64_emit failed");
                o->signo = 99;
                return;
            }
            uint64_t *values = calloc(2u * b.nops + 2u, sizeof *values);
            ((IrX64Fn)(uintptr_t)jit_code)(&s, &m, &e, values);
            free(values);
            ++jit_blocks;
        } else if (ir_interp_run(&in, &b, &s, &m, &e)) {
            snprintf(o->why, sizeof o->why, "interpreter out of memory");
            o->signo = 99;
            return;
        }
        if (s.pc != e.pc && e.kind != IR_EXIT_TRAP) {
            snprintf(o->why, sizeof o->why, "state pc %" PRIx64 " != exit pc %" PRIx64, s.pc, e.pc);
            o->signo = 99;
            return;
        }
        if (e.kind == IR_EXIT_JUMP) continue;
        uint64_t key = e.kind == IR_EXIT_TRAP ? e.pc : s.pc;
        switch (e.kind) {
        case IR_EXIT_SYSCALL: o->signo = 98; break;
        case IR_EXIT_FAULT:
            o->signo = e.fault == IR_FAULT_GENERAL ? SIGBUS_ : SIGSEGV_;
            o->fault = e.info;
            break;
        default:
            if (e.trap == IR_TRAP_BREAKPOINT) {
                o->signo = SIGTRAP_;
                key -= (key & 1) ? 2 : 4; // the BKPT's own address, as Linux reports it
            } else if (e.trap == IR_TRAP_GENERAL) {
                o->signo = SIGBUS_;
            } else {
                o->signo = SIGILL_;
            }
            break;
        }
        o->pc = aarch32_key_address(key);
        s.pc = key;
        break;
    }
    if (!o->signo && blocks == 256) {
        snprintf(o->why, sizeof o->why, "did not reach the end");
        o->signo = 97;
    }
    for (int i = 0; i < 15; ++i) {
        o->r[i] = (uint32_t)s.x[i];
        if (s.x[i] >> 32) {
            snprintf(o->why, sizeof o->why, "r%d has an upper half: %" PRIx64, i, s.x[i]);
            o->signo = 96;
        }
    }
    o->cpsr = (uint32_t)aarch64_cpu_state_pstate(&s);
    o->fpscr = (s.fpsr & 0xf800009fu) | (s.fpcr & 0x07ff0000u);
    for (int i = 0; i < 32; ++i) memcpy(&o->d[i], s.vreg[i / 2] + 8 * (i % 2), 8);
    o->code_written = mem.code_written;
    memcpy(o->data, mem.data, A32_DATA_SIZE);
}

// ---- Comparing -----------------------------------------------------------------------------------

// Mismatches by the name of their case, for the summary.
static struct { const char *name; unsigned n; } tallies[64];
static void tally(const char *name) {
    for (unsigned i = 0; i < 64; ++i) {
        if (!tallies[i].name) tallies[i].name = name;
        if (!strcmp(tallies[i].name, name)) {
            ++tallies[i].n;
            return;
        }
    }
}

static void dump_case(const Case *c) {
    fprintf(stderr, "  code:");
    for (uint32_t a = A32_CODE_BASE + SNIPPET; a < c->end;) {
        const unsigned char *p = c->in.code + (a - A32_CODE_BASE);
        if (c->entry_key & 1) {
            uint32_t hw = p[0] | p[1] << 8;
            if ((hw >> 11) >= 0x1d) {
                fprintf(stderr, " %04x %04x", hw, (uint32_t)(p[2] | p[3] << 8));
                a += 4;
            } else {
                fprintf(stderr, " %04x", hw);
                a += 2;
            }
        } else {
            fprintf(stderr, " %08x", get32(p));
            a += 4;
        }
    }
    fprintf(stderr, "\n  in:");
    for (int i = 0; i < 15; ++i) fprintf(stderr, " r%d=%08x", i, c->in.r[i]);
    fprintf(stderr, " apsr=%08x fpscr=%08x\n ", c->in.apsr, c->in.fpscr);
    for (int i = 0; i < 32; ++i) fprintf(stderr, " d%d=%016" PRIx64 "%s", i, c->in.d[i], i % 6 == 5 ? "\n " : "");
    fprintf(stderr, "\n");
}

enum { CPSR_COMPARED = 0xf80f0000u, CPSR_T = 0x20u, CPSR_IT = 0x0600fc00u };

// What qemu-arm maps for the oracle (its /proc/self/maps after the cases), but the case's pages:
// a case whose address registers went astray may read or write there under qemu and fault here.
// Such a case says nothing: it is counted, not compared; as is one that stored to its code page,
// where under qemu its end stub is.
static struct { uint64_t lo, hi; } qemu_maps[256];
static unsigned nqemu_maps, inconclusive;

static void read_qemu_maps(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (nqemu_maps < 256 && fgets(line, sizeof line, f)) {
        unsigned long long lo, hi;
        if (sscanf(line, "%llx-%llx", &lo, &hi) != 2) continue;
        if (lo <= A32_CODE_BASE && A32_CODE_BASE < hi) continue;
        if (lo <= A32_DATA_BASE && A32_DATA_BASE < hi) continue;
        if (lo <= A32_CTX_BASE && A32_CTX_BASE < hi) continue;
        qemu_maps[nqemu_maps].lo = lo, qemu_maps[nqemu_maps].hi = hi;
        ++nqemu_maps;
    }
    fclose(f);
}

static int qemu_maps_has(uint64_t address) {
    for (unsigned i = 0; i < nqemu_maps; ++i)
        if (qemu_maps[i].lo <= address && address < qemu_maps[i].hi) return 1;
    return 0;
}

static int compare(const Case *c, const A32CaseOut *want, const Outcome *got, int mode) {
    char what[160] = "";
    if ((got->signo == SIGSEGV_ && qemu_maps_has(got->fault)) || got->code_written) {
        ++inconclusive;
        return 0;
    }
    if (got->signo >= 96) snprintf(what, sizeof what, "%s", got->why);
    else if (want->signo != got->signo)
        snprintf(what, sizeof what, "signal %u at %08x, qemu %u at %08x", got->signo, got->pc, want->signo, want->pc);
    else if (want->signo && want->pc != got->pc) snprintf(what, sizeof what, "signal pc %08x, qemu %08x", got->pc, want->pc);
    else {
        uint32_t mask = CPSR_COMPARED | (want->signo ? CPSR_T | CPSR_IT : 0);
        if ((want->cpsr & mask) != (got->cpsr & mask))
            snprintf(what, sizeof what, "cpsr %08x, qemu %08x", got->cpsr & mask, want->cpsr & mask);
        for (int i = 0; i < 15 && !what[0]; ++i)
            if (want->r[i] != got->r[i]) snprintf(what, sizeof what, "r%d %08x, qemu %08x", i, got->r[i], want->r[i]);
        if (!what[0] && want->fpscr != got->fpscr)
            snprintf(what, sizeof what, "fpscr %08x, qemu %08x", got->fpscr, want->fpscr);
        for (int i = 0; i < 32 && !what[0]; ++i)
            if (want->d[i] != got->d[i])
                snprintf(what, sizeof what, "d%d %016" PRIx64 ", qemu %016" PRIx64, i, got->d[i], want->d[i]);
        for (unsigned i = 0; i < A32_DATA_SIZE && !what[0]; ++i)
            if (want->data[i] != got->data[i])
                snprintf(what, sizeof what, "data +%#x: %02x, qemu %02x", i, got->data[i], want->data[i]);
    }
    ++compared;
    if (!what[0]) return 0;
    tally(c->name);
    if (++failures <= 25) {
        fprintf(stderr, "MISMATCH %s (%s): %s\n", c->name, mode_name[mode], what);
        dump_case(c);
    }
    return 1;
}

// ---- The oracle -----------------------------------------------------------------------------------

static int run_oracle(const char *qemu, const char *oracle, const char *work, A32CaseOut *outs) {
    char in_path[512], out_path[512];
    snprintf(in_path, sizeof in_path, "%s/a32_cases.%d.in", work, (int)getpid());
    snprintf(out_path, sizeof out_path, "%s/a32_cases.%d.out", work, (int)getpid());
    char maps_path[512];
    snprintf(maps_path, sizeof maps_path, "%s/a32_cases.%d.maps", work, (int)getpid());
    FILE *f = fopen(in_path, "wb");
    if (!f) return -1;
    for (unsigned i = 0; i < ncases; ++i) fwrite(&cases[i].in, sizeof cases[i].in, 1, f);
    if (fclose(f)) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        if (!freopen(in_path, "rb", stdin) || !freopen(out_path, "wb", stdout)) _exit(126);
        execl(qemu, qemu, "-cpu", "max", oracle, maps_path, (char *)NULL);
        _exit(127);
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) < 0) return -1;
    unlink(in_path);
    read_qemu_maps(maps_path);
    unlink(maps_path);
    f = fopen(out_path, "rb");
    if (!f) return -1;
    size_t got = fread(outs, sizeof *outs, ncases, f);
    fclose(f);
    unlink(out_path);
    if (!WIFEXITED(status) || WEXITSTATUS(status) || got != ncases) {
        fprintf(stderr, "the oracle stopped (status %#x) after %zu of %u cases\n", status, got, ncases);
        return -1;
    }
    return 0;
}

// ---- What qemu cannot show: the exits to the engine ------------------------------------------------

// Lifts and runs the code at `key` (one block) from a state with `sync_hi`, and returns its exit.
static IrExit run_one(const unsigned char *code, unsigned len, uint64_t key, uint64_t sync_hi, AArch64CpuState *s) {
    static Mem mem;
    memset(&mem, 0, sizeof mem);
    memcpy(mem.code + SNIPPET, code, len);
    mem.fetch_lo = A32_CODE_BASE + SNIPPET;
    mem.fetch_hi = A32_CODE_BASE + SNIPPET + len;
    aarch64_cpu_state_init(s, NULL);
    s->aarch32 = 1;
    s->sync_hi = sync_hi;
    s->pc = key;
    IrMemory m = {.ctx = &mem, .read = mem_read, .write = mem_write};
    AArch64LiftSource src = {.ctx = &mem, .fetch = fetch};
    static IrInterp in;
    static IrBlock b;
    static int ready;
    if (!ready) {
        ir_interp_init(&in);
        ir_block_init(&b, &aarch32_ir_guest);
        ready = 1;
    }
    IrExit e;
    memset(&e, 0, sizeof e);
    char why[160];
    if (aarch32_lift_block(&b, key, &src, NULL) || ir_check(&b, why, sizeof why) || ir_interp_run(&in, &b, s, &m, &e)) {
        e.kind = 0xff;
        return e;
    }
    return e;
}

static unsigned exit_checks(void) {
    unsigned bad = 0;
    AArch64CpuState s;
    const uint32_t at = A32_CODE_BASE + SNIPPET;
    // SVC leaves as a system call, the pc after it (with T).
    static const unsigned char svc_a32[] = {0x00, 0x00, 0xa0, 0xe3, 0x00, 0x00, 0x00, 0xef}; // mov r0, #0; svc #0
    IrExit e = run_one(svc_a32, sizeof svc_a32, at, 0, &s);
    if (e.kind != IR_EXIT_SYSCALL || s.pc != at + 8) ++bad, fprintf(stderr, "a32 svc: exit %u pc %" PRIx64 "\n", e.kind, s.pc);
    static const unsigned char svc_t32[] = {0x00, 0x20, 0x00, 0xdf}; // movs r0, #0; svc #0
    e = run_one(svc_t32, sizeof svc_t32, at | 1u, 0, &s);
    if (e.kind != IR_EXIT_SYSCALL || s.pc != ((at + 4) | 1u))
        ++bad, fprintf(stderr, "t32 svc: exit %u pc %" PRIx64 "\n", e.kind, s.pc);
    // SVC in an IT block (it eq; svceq) with Z clear: not taken, the block goes on after it.
    static const unsigned char svc_it[] = {0x08, 0xbf, 0x00, 0xdf, 0x00, 0xbf}; // it eq; svceq #0; nop
    e = run_one(svc_it, sizeof svc_it, at | 1u, 0, &s);
    if (e.kind != IR_EXIT_JUMP || s.pc != ((at + 4) | 1u)) ++bad, fprintf(stderr, "t32 svceq: exit %u pc %" PRIx64 "\n", e.kind, s.pc);
    // A DSB or ISB leaves the block when the guest named changed code (sync_hi), and not otherwise.
    static const unsigned char isb[] = {0x6f, 0xf0, 0x7f, 0xf5, 0x01, 0x00, 0x80, 0xe2}; // isb; add r0, r0, #1
    e = run_one(isb, sizeof isb, at, 1, &s);
    if (e.kind != IR_EXIT_JUMP || s.pc != at + 4 || s.x[0] != 0) ++bad, fprintf(stderr, "isb: pc %" PRIx64 "\n", s.pc);
    e = run_one(isb, sizeof isb, at, 0, &s);
    if (e.kind != IR_EXIT_JUMP || s.pc != at + 8 || s.x[0] != 1) ++bad, fprintf(stderr, "isb (none): pc %" PRIx64 "\n", s.pc);
    // A block stopped inside an IT block goes on with ITSTATE in its key.
    static const unsigned char it[] = {0x0c, 0xbf, 0x01, 0x30, 0x02, 0x30}; // ite eq; addeq r0, #1; addne r0, #2
    AArch64LiftOptions one = {.max_insns = 2};
    static Mem mem;
    memset(&mem, 0, sizeof mem);
    memcpy(mem.code + SNIPPET, it, sizeof it);
    mem.fetch_lo = at, mem.fetch_hi = at + sizeof it;
    AArch64LiftSource src = {.ctx = &mem, .fetch = fetch};
    IrBlock b;
    ir_block_init(&b, &aarch32_ir_guest);
    if (aarch32_lift_block(&b, at | 1u, &src, &one) || b.term.kind != IR_TERM_JUMP ||
        aarch32_key_itstate(b.term.pc) != 0x18 || aarch32_key_address(b.term.pc) != at + 4)
        ++bad, fprintf(stderr, "it: the block does not end with ITSTATE 0x18 (NE, last) at +4\n");
    ir_block_destroy(&b);
    // The CPSR GuestContext keeps (arm64 Linux's compat layout), and back.
    aarch64_cpu_state_init(&s, NULL);
    s.aarch32 = 1, s.n = 1, s.c = 1, s.ge = 0x5, s.q = 1;
    s.pc = aarch32_key(0x12344, 1, 0x1c); // Thumb, inside an IT block
    s.x[3] = 0x89abcdefu;
    GuestContext ctx;
    memset(&ctx, 0, sizeof ctx);
    aarch64_cpu_state_save(&s, &ctx);
    uint64_t want = 0xa0000000u | 0x10u | 0x20u | 1u << 27 | 0x5u << 16 | (0x1cu & 3u) << 25 | (0x1cu >> 2) << 10;
    if (ctx.pstate != want || ctx.pc != 0x12344)
        ++bad, fprintf(stderr, "save: pstate %#" PRIx64 " (want %#" PRIx64 ") pc %#" PRIx64 "\n", ctx.pstate, want, ctx.pc);
    AArch64CpuState back;
    aarch64_cpu_state_init(&back, NULL);
    aarch64_cpu_state_load(&back, &ctx);
    if (!back.aarch32 || back.pc != s.pc || back.ge != 5 || !back.q || !back.n || back.z || !back.c || back.x[3] != s.x[3])
        ++bad, fprintf(stderr, "load: pc %#" PRIx64 " ge %u q %u\n", back.pc, back.ge, back.q);
    ctx.pstate = 0x60000000u; // AArch64 again
    ctx.pc = 0x400000;
    aarch64_cpu_state_load(&back, &ctx);
    if (back.aarch32 || back.pc != 0x400000 || !back.z || !back.c)
        ++bad, fprintf(stderr, "load to AArch64: aarch32 %u pc %#" PRIx64 "\n", back.aarch32, back.pc);
    return bad;
}

int main(void) {
    unsigned bad_exits = exit_checks();
    if (bad_exits) {
        printf("test_a32_diff: %u exit checks failed\n", bad_exits);
        return 1;
    }
    const char *oracle = getenv("A32_ORACLE"), *qemu = getenv("A32_QEMU"), *work = getenv("A32_WORK");
    if (!oracle || !*oracle || access(oracle, X_OK)) {
        printf("test_a32_diff: SKIPPED (no oracle: run.sh builds it with zig; A32_ORACLE)\n");
        return 0;
    }
    if (!qemu || !*qemu || access(qemu, X_OK)) {
        printf("test_a32_diff: SKIPPED (no qemu-arm: A32_QEMU)\n");
        return 0;
    }
    if (!work || !*work) work = "/tmp";
    if (getenv("A32_DIFF_SEED")) rng = strtoull(getenv("A32_DIFF_SEED"), NULL, 0);
    unsigned count = getenv("A32_DIFF_COUNT") ? (unsigned)strtoul(getenv("A32_DIFF_COUNT"), NULL, 0) : 400;
    verbose = getenv("A32_DIFF_VERBOSE") != NULL;
    uint64_t seed = rng;
    cases = calloc(MAX_CASES, sizeof *cases);
    jit_code = mmap(NULL, JIT_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (!cases || jit_code == MAP_FAILED) return 1;

    // A32_DIFF_WORDS: only these words, each a case of its own with random registers ("a:" A32,
    // "t:" T32 with the first halfword high), for looking into one.
    const char *words = getenv("A32_DIFF_WORDS");
    if (words && *words) count = 0;
    for (const char *p = words; p && *p;) {
        int thumb = *p == 't';
        uint32_t w = (uint32_t)strtoul(p + 2, (char **)&p, 16);
        while (*p == ' ') ++p;
        for (unsigned k = 0; k < 8; ++k) {
            Snip s;
            begin_fp("word", thumb, &s);
            for (int r = 0; r < 13; ++r) set_base((unsigned)r, 1);
            if (thumb && (w >> 16) < 0xe800) t16(&s, w & 0xffffu);
            else if (thumb) t32(&s, w >> 16, w & 0xffffu);
            else a32(&s, w);
            finish(&s);
        }
    }
    if (!words || !*words) g_a32_hand(), g_t32_hand();
    for (unsigned i = 0; i < count; ++i) {
        g_dp(0), g_dp(1), g_dp(2), g_dp(0), g_dp(1);
        g_mul(), g_halfmul();
        for (int k = 0; k < 4; ++k) g_media();
        g_ls(), g_ls(), g_ldm(), g_excl(), g_branch();
        g_t16(), g_t16(), g_t32(), g_t32(), g_t32(), g_tmem(), g_tmem(), g_tmem();
        g_it(), g_it(), g_tbranch();
        for (int t = 0; t < 2; ++t) {
            g_vfp(t), g_vfp(t), g_vfp(t);
            g_vfp_plain(t), g_vfp_plain(t), g_vfp_plain(t);
            g_neon(t), g_neon(t), g_neon(t), g_neon(t);
            g_neon_ls(t), g_neon_ls(t);
            g_crc32(t);
        }
    }

    A32CaseOut *outs = calloc(ncases, sizeof *outs);
    if (!outs || run_oracle(qemu, oracle, work, outs)) return 1;
    unsigned signals = 0;
    for (unsigned i = 0; i < ncases; ++i) {
        signals += outs[i].signo != 0;
        for (int mode = 0; mode < MODES; ++mode) {
            Outcome o;
            run_here(&cases[i], &outs[i], mode, &o);
            if (compare(&cases[i], &outs[i], &o, mode) && verbose) fprintf(stderr, "  case %u\n", i);
        }
    }
    printf("test_a32_diff: %u cases (%u ending in a signal under qemu), seed %#" PRIx64 ", %u comparisons, "
           "%u blocks lifted, %u of them movable, %u run by the JIT: %u mismatches (%u runs inconclusive: a fault where qemu maps, or a store to the code)\n",
           ncases, signals, seed, compared, lifted, moved_blocks, jit_blocks, failures, inconclusive);
    for (unsigned i = 0; i < 64 && tallies[i].name; ++i) printf("  %s: %u mismatches\n", tallies[i].name, tallies[i].n);
    return failures ? 1 : 0;
}
