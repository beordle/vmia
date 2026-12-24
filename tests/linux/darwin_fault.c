// A Darwin arm64 program (as darwin_bare.c: no file of macOS, system calls of its own) whose loads
// and stores fault in the middle of a block of straight code. Its SIGSEGV and SIGBUS handler records
// what the signal's context holds, mends the cause (the page's protection, its mapping, or the base
// register) and returns. Checked are, at the fault, the pc, the address, every general register, the
// flags and every vector register, as the instructions before the fault left them and none after it;
// and, once the instruction ran again, the registers and the memory at the end of the block. The
// Linux worker runs such a program's loads and stores at the guest's own addresses and learns of a
// fault from the host's page tables (runtime/refactor/56-host-emit.md, section 7); with --debug
// no-direct-mmu it finds the fault itself, and what the program sees is the same.
//
// Every case runs twice with its memory there, so that its translation is linked to those around it,
// then with the fault; from the program's own file (translations shared by the instance's processes,
// and kept) and from a copy in memory that can be written (the thread's own translations).
//
// darwin_fault bus FILE: a page of a file mapped past its end, which a program is told of by SIGBUS.
#include <stdint.h>

typedef struct { uint64_t value, second; int failed; } Result;

static Result call(uint64_t number, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) {
    register uint64_t x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d,
                      x4 __asm__("x4") = e, x5 __asm__("x5") = f, x16 __asm__("x16") = number;
    uint64_t failed;
    __asm__ volatile("svc #0x80\n cset %0, cs"
                     : "=r"(failed), "+r"(x0), "+r"(x1)
                     : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16) : "cc", "memory", "x6", "x7", "x17");
    return (Result){x0, x1, (int)failed};
}

enum { SYS_exit = 1, SYS_fork = 2, SYS_write = 4, SYS_open = 5, SYS_wait4 = 7, SYS_sigaction = 46,
       SYS_munmap = 73, SYS_mprotect = 74, SYS_mmap = 197, SYS_ftruncate = 201 };
enum { PAGE = 16384, READ = 1, WRITE = 2, EXEC = 4 };

static unsigned failures;
extern char probe_done[];

static void say(const char *text) {
    uint64_t n = 0;
    while (text[n]) ++n;
    (void)call(SYS_write, 1, (uint64_t)text, n, 0, 0, 0);
}

static void say_number(uint64_t v) {
    char text[20] = " 0x";
    for (int i = 0; i < 16; ++i) text[3 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 15];
    text[19] = 0;
    say(text);
}

static void check(int ok, const char *what) {
    say(ok ? "ok " : "FAILED ");
    say(what);
    say("\n");
    failures += !ok;
}

static uint64_t address(const void *p) {
    __asm__("" : "+r"(p));
    return (uint64_t)p;
}

// Nothing relocates a pointer in this image's data: how far from its linked address it was loaded.
static uint64_t slide(void) {
    static const void *const volatile linked = (const void *)probe_done;
    uint64_t here;
    __asm__("adrp %0, probe_done\n add %0, %0, :lo12:probe_done" : "=r"(here));
    return here - (uint64_t)linked;
}

static char *map_at(uint64_t at, uint64_t size, uint64_t protection) {
    Result r = call(SYS_mmap, at, size, protection, at ? 0x1012 : 0x1002, ~0ull, 0); // PRIVATE|ANON, FIXED
    return r.failed ? 0 : (char *)r.value;
}

static void protect(uint64_t at, uint64_t size, uint64_t protection) {
    if (call(SYS_mprotect, at, size, protection, 0, 0, 0).failed) check(0, "mprotect");
}

// Everything a thread has but its pc: v first, for its alignment.
typedef struct {
    uint64_t v[32][2];
    uint64_t x[31], sp;
    uint64_t nzcv;
} Registers;

// probe(in, out, code): the registers of `in`, `code`, which ends in a branch to probe_done, then the
// registers there in `out`. x28 is the probe's own (it holds `out`), and so is sp.
void probe(const Registers *in, Registers *out, const void *code);
__asm__(".text\n .global probe\n probe:\n"
        " stp x19, x20, [sp, #-176]!\n stp x21, x22, [sp, #16]\n stp x23, x24, [sp, #32]\n"
        " stp x25, x26, [sp, #48]\n stp x27, x28, [sp, #64]\n stp x29, x30, [sp, #80]\n"
        " stp d8, d9, [sp, #96]\n stp d10, d11, [sp, #112]\n stp d12, d13, [sp, #128]\n stp d14, d15, [sp, #144]\n"
        " str x2, [sp, #160]\n mov x28, x1\n mov x1, x0\n"
        " ldp q0, q1, [x1, #0]\n ldp q2, q3, [x1, #32]\n ldp q4, q5, [x1, #64]\n ldp q6, q7, [x1, #96]\n"
        " ldp q8, q9, [x1, #128]\n ldp q10, q11, [x1, #160]\n ldp q12, q13, [x1, #192]\n ldp q14, q15, [x1, #224]\n"
        " ldp q16, q17, [x1, #256]\n ldp q18, q19, [x1, #288]\n ldp q20, q21, [x1, #320]\n ldp q22, q23, [x1, #352]\n"
        " ldp q24, q25, [x1, #384]\n ldp q26, q27, [x1, #416]\n ldp q28, q29, [x1, #448]\n ldp q30, q31, [x1, #480]\n"
        " add x1, x1, #512\n ldr x0, [x1, #256]\n msr nzcv, x0\n"
        " ldp x2, x3, [x1, #16]\n ldp x4, x5, [x1, #32]\n ldp x6, x7, [x1, #48]\n ldp x8, x9, [x1, #64]\n"
        " ldp x10, x11, [x1, #80]\n ldp x12, x13, [x1, #96]\n ldp x14, x15, [x1, #112]\n ldr x17, [x1, #136]\n"
        " ldp x19, x20, [x1, #152]\n ldp x21, x22, [x1, #168]\n ldp x23, x24, [x1, #184]\n"
        " ldp x25, x26, [x1, #200]\n ldr x27, [x1, #216]\n ldp x29, x30, [x1, #232]\n"
        " ldr x16, [sp, #160]\n ldp x0, x1, [x1]\n br x16\n"
        ".global probe_done\n probe_done:\n"
        " stp q0, q1, [x28, #0]\n stp q2, q3, [x28, #32]\n stp q4, q5, [x28, #64]\n stp q6, q7, [x28, #96]\n"
        " stp q8, q9, [x28, #128]\n stp q10, q11, [x28, #160]\n stp q12, q13, [x28, #192]\n stp q14, q15, [x28, #224]\n"
        " stp q16, q17, [x28, #256]\n stp q18, q19, [x28, #288]\n stp q20, q21, [x28, #320]\n stp q22, q23, [x28, #352]\n"
        " stp q24, q25, [x28, #384]\n stp q26, q27, [x28, #416]\n stp q28, q29, [x28, #448]\n stp q30, q31, [x28, #480]\n"
        " add x28, x28, #512\n stp x0, x1, [x28]\n mrs x0, nzcv\n str x0, [x28, #256]\n"
        " stp x2, x3, [x28, #16]\n stp x4, x5, [x28, #32]\n stp x6, x7, [x28, #48]\n stp x8, x9, [x28, #64]\n"
        " stp x10, x11, [x28, #80]\n stp x12, x13, [x28, #96]\n stp x14, x15, [x28, #112]\n stp x16, x17, [x28, #128]\n"
        " stp x19, x20, [x28, #152]\n stp x21, x22, [x28, #168]\n stp x23, x24, [x28, #184]\n"
        " stp x25, x26, [x28, #200]\n str x27, [x28, #216]\n stp x29, x30, [x28, #232]\n"
        " ldp x21, x22, [sp, #16]\n ldp x23, x24, [sp, #32]\n ldp x25, x26, [sp, #48]\n ldp x27, x28, [sp, #64]\n"
        " ldp x29, x30, [sp, #80]\n ldp d8, d9, [sp, #96]\n ldp d10, d11, [sp, #112]\n ldp d12, d13, [sp, #128]\n"
        " ldp d14, d15, [sp, #144]\n ldp x19, x20, [sp], #176\n ret\n");

// ---- The cases -------------------------------------------------------------------------------------
//
// Before the instruction: x3 += 1, x4 += x5 with flags, x9 = 77, v5 ^= v6, v7 += v8 (.4s). After it:
// x9 = 88, x3 += 1, x4 -= 1 with flags, v5 ^= v7. x9's 77 and the first flags are seen by nobody but
// a handler. x1 is the address, x2 and x6 general values, v2 and v3 vector ones. The code ends in a
// jump through x30 (probe_done), so that it runs wherever it is copied to.
#define CASE(name, before, faults, after)                                                                   \
    extern char case_##name[], fault_##name[], end_##name[];                                                \
    __asm__(".text\n .global case_" #name "\n case_" #name ":\n add x3, x3, #1\n adds x4, x4, x5\n"         \
            " mov x9, #77\n eor v5.16b, v5.16b, v6.16b\n add v7.4s, v7.4s, v8.4s\n" before "\n"             \
            ".global fault_" #name "\n fault_" #name ": " faults "\n"                                       \
            " mov x9, #88\n add x3, x3, #1\n subs x4, x4, #1\n eor v5.16b, v5.16b, v7.16b\n" after "\n"     \
            " ret\n.global end_" #name "\n end_" #name ":\n")

CASE(ldr, "", "ldr x2, [x1]", "");
CASE(ldr_base, "", "ldr x1, [x1]", "");
CASE(ldrsb, "", "ldrsb w2, [x1]", "");
CASE(str, "", "str x2, [x1]", "");
CASE(str_zero, "", "str wzr, [x1]", "");
CASE(strh, "", "strh w2, [x1]", "");
CASE(ldp, "", "ldp x2, x6, [x1]", "");
CASE(stp, "", "stp x2, x6, [x1]", "");
CASE(ldr_q, "", "ldr q2, [x1]", "");
CASE(str_q, "", "str q2, [x1]", "");
CASE(ldp_q, "", "ldp q2, q3, [x1]", "");
CASE(stp_q, "", "stp q2, q3, [x1]", "");
CASE(str_d, "", "str d2, [x1]", "");
CASE(post, "", "str x2, [x1], #16", "");
CASE(pre, "", "ldr x2, [x1, #8]!", "");
CASE(second_ldr, "ldr x2, [x1]", "ldr x6, [x1, #8]", "");
CASE(second_str, "str x2, [x1]", "str x6, [x1, #8]", "str q2, [x1, #16]");
CASE(second_q, "str q2, [x1, #-8]", "str q3, [x1, #8]", "");
CASE(second_stp_q, "str x2, [x1]", "stp q2, q3, [x1, #16]", "");
// An address made by adding, which the access may take as its displacement; and one from a register
// that the access before it has looked at (with a tag, when the fault is of a tagged address).
CASE(up_ldr, "", "ldr x2, [x1, #1032]", "");
CASE(down_ldr, "", "ldur x2, [x1, #-248]", "");
CASE(far_ldr, "ldr x2, [x1]", "ldr x6, [x1, #2048]", "");
CASE(up_str, "", "str x2, [x1, #1032]", "");
CASE(down_str, "", "stur x2, [x1, #-248]", "");
CASE(up_str_q, "", "str q2, [x1, #1040]", "");
CASE(far_str, "ldr x2, [x1]", "str x6, [x1, #2048]", "");
CASE(ld1, "", "ld1 {v2.16b, v3.16b}, [x1]", "");
CASE(add, "", ".arch_extension lse\n ldadd x2, x6, [x1]", "");
CASE(cas, "", ".arch_extension lse\n cas x2, x6, [x1]", "");
CASE(ldxr, "", "ldaxr x2, [x1]", "");
CASE(stxr, "ldr x2, [x1]\n ldaxr x2, [x1]\n add x2, x2, #1", "nop", "stlxr w6, x2, [x1]"); // no fault of its own

// ---- The handler -----------------------------------------------------------------------------------

__asm__(".text\n .global sigtramp\n sigtramp:\n"
        " mov x19, x4\n mov x20, x1\n mov x8, x0\n mov w0, w2\n mov x1, x3\n mov x2, x4\n blr x8\n"
        " mov x0, x19\n mov x1, x20\n mov x16, #184\n svc #0x80\n brk #1\n");
extern char sigtramp[];

typedef struct { // struct __darwin_mcontext64
    uint64_t far;
    uint32_t esr, exception;
    uint64_t x[29], fp, lr, sp, pc;
    uint32_t cpsr, flags;
    uint64_t v[32][2];
} Machine;

enum { MEND_PROTECTION, MEND_MAPPING, MEND_BASE };
static struct {
    int count, signal, code;
    uint64_t info_address;
    Machine at; // the last fault's
    int mend;
    uint64_t page, base;
} seen;

static void on_fault(int signo, void *info, void *context) {
    Machine *m = *(Machine **)((char *)context + 48); // uc_mcontext
    seen.count++;
    seen.signal = signo;
    seen.code = ((int *)info)[2];
    seen.info_address = *(uint64_t *)((char *)info + 24);
    seen.at = *m;
    if (seen.count > 4) {
        say("FAILED the same fault again and again\n");
        (void)call(SYS_exit, 3, 0, 0, 0, 0, 0);
    }
    if (seen.mend == MEND_PROTECTION) protect(seen.page, PAGE, READ | WRITE);
    else if (seen.mend == MEND_MAPPING) map_at(seen.page, PAGE, READ | WRITE);
    else m->x[1] = seen.base;
}

// ---- What a case should see --------------------------------------------------------------------------

static uint64_t flags_of(uint64_t a, uint64_t b, uint64_t r, int subtract) { // NZCV of r = a + b or a - b
    uint64_t n = r >> 63, z = r == 0, c = subtract ? a >= b : r < a;
    uint64_t v = (subtract ? (a ^ b) & (a ^ r) : ~(a ^ b) & (a ^ r)) >> 63;
    return n << 31 | z << 30 | c << 29 | v << 28;
}

static uint64_t add_4s(uint64_t a, uint64_t b) { // two lanes of it
    const uint64_t high = 0xffffffff00000000ull;
    return ((a & high) + (b & high)) | (uint32_t)(a + b);
}

static void step_before(Registers *r) {
    uint64_t sum = r->x[4] + r->x[5];
    r->x[3] += 1;
    r->nzcv = flags_of(r->x[4], r->x[5], sum, 0);
    r->x[4] = sum;
    r->x[9] = 77;
    for (int i = 0; i < 2; ++i) {
        r->v[5][i] ^= r->v[6][i];
        r->v[7][i] = add_4s(r->v[7][i], r->v[8][i]);
    }
}

static void step_after(Registers *r) {
    r->x[9] = 88;
    r->x[3] += 1;
    r->nzcv = flags_of(r->x[4], 1, r->x[4] - 1, 1);
    r->x[4] -= 1;
    for (int i = 0; i < 2; ++i) r->v[5][i] ^= r->v[7][i];
}

static void fill(Registers *r, uint64_t seed) {
    uint64_t *w = (uint64_t *)r;
    for (unsigned i = 0; i < sizeof(*r) / 8; ++i) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        w[i] = seed ^ seed >> 29;
    }
    r->nzcv = seed & 0xf0000000u;
}

static int same(const char *when, const Registers *got, const Registers *want) {
    int ok = 1;
    for (unsigned i = 0; i < 31; ++i) {
        if (i == 16 || i == 18 || i == 28 || got->x[i] == want->x[i]) continue; // the probe's, the platform's
        say(when), say(": x"), say_number(i), say(" is"), say_number(got->x[i]), say(", not"), say_number(want->x[i]), say("\n");
        ok = 0;
    }
    if (got->nzcv != want->nzcv) {
        say(when), say(": flags"), say_number(got->nzcv), say(", not"), say_number(want->nzcv), say("\n");
        ok = 0;
    }
    for (unsigned i = 0; i < 64; ++i) {
        if (got->v[i / 2][i % 2] == want->v[i / 2][i % 2]) continue;
        say(when), say(": v"), say_number(i / 2), say(i % 2 ? " high" : " low"), say_number(got->v[i / 2][i % 2]);
        say(", not"), say_number(want->v[i / 2][i % 2]), say("\n");
        ok = 0;
    }
    return ok;
}

static char *pages;   // three pages: the second is what faults
static char *copies;  // a page the cases' code is copied to
static uint64_t copied;

typedef struct {
    const char *name;
    const char *code, *fault, *end;
    int64_t at;          // the memory looked at (x1, but for `reach`), from the second page's start
    int64_t bad;         // the first byte the instruction may not reach, from there; the address told
    void (*does)(Registers *r, uint64_t *memory); // the faulting instruction and what `before`, `after` add
    void (*did_before)(Registers *r, uint64_t *memory);
    int64_t reach; // from x1 to the memory looked at: x1 is this much before `at`
} Case;

// The memory at x1 as words, which may lie across the page's start.
static uint64_t peek(uint64_t at) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= (uint64_t)((volatile unsigned char *)at)[i] << (8 * i);
    return v;
}

static void copy(void *to, const void *from, uint64_t n) {
    for (uint64_t i = 0; i < n; ++i) ((volatile char *)to)[i] = ((const char *)from)[i];
}

typedef enum { FAULT_NONE, FAULT_READ_ONLY, FAULT_NO_ACCESS, FAULT_UNMAPPED, FAULT_WILD, FAULT_TAGGED, FAULTS } Fault;
static const char fault_names[FAULTS][16] = {"none", "read-only page", "no access", "unmapped", "wild address", "tagged address"};

static void run_case(const Case *c, Fault fault, int private_code) {
    static Registers in, out, want;
    static uint64_t memory[8], result[8];
    const uint64_t second = (uint64_t)pages + PAGE, at = second + (uint64_t)c->at;
    int ok = 1;
    const char *code = c->code;
    if (private_code) {
        // A place of its own for each case: what is translated here is code that can change.
        uint64_t bytes = (uint64_t)(c->end - c->code);
        code = copies + copied;
        copy(copies + copied, c->code, bytes);
        for (uint64_t line = 0; line < bytes; line += 32) __asm__ volatile("ic ivau, %0" : : "r"(code + line));
        __asm__ volatile("dsb ish\n isb");
        copied += (bytes + 63) & ~63ull;
    }
    for (int round = 0; round < 4; ++round) {
        const Fault now = round == 2 ? fault : FAULT_NONE;
        fill(&in, 0x9e3779b97f4a7c15ull * (uint64_t)(round + 1 + 8 * fault));
        fill((Registers *)&want, 5);
        for (int i = 0; i < 8; ++i) memory[i] = want.x[i];
        copy((void *)(at - 16), memory, 64);
        const uint64_t base = at - (uint64_t)c->reach;
        in.x[1] = base;
        in.x[30] = address(probe_done);
        if (now == FAULT_WILD) in.x[1] = base | 0x5ull << 44;
        if (now == FAULT_TAGGED) in.x[1] = base | 0xa5ull << 56;
        want = in;
        step_before(&want);
        if (c->did_before) c->did_before(&want, memory + 2);

        seen.count = 0;
        seen.page = second;
        seen.base = base;
        seen.mend = now == FAULT_UNMAPPED ? MEND_MAPPING : now == FAULT_WILD ? MEND_BASE : MEND_PROTECTION;
        if (now == FAULT_READ_ONLY || now == FAULT_TAGGED) protect(second, PAGE, now == FAULT_TAGGED ? 0 : READ);
        if (now == FAULT_NO_ACCESS) protect(second, PAGE, 0);
        if (now == FAULT_UNMAPPED) {
            (void)call(SYS_munmap, second, PAGE, 0, 0, 0, 0);
            for (int i = 0; i < 8; ++i) // the new page's zeros
                for (int j = 0; j < 8; ++j)
                    if (at - 16 + (uint64_t)(8 * i + j) >= second) memory[i] &= ~(0xffull << (8 * j));
        }
        probe(&in, &out, code);

        if (now != FAULT_NONE) {
            static Registers at_fault;
            for (int i = 0; i < 29; ++i) at_fault.x[i] = seen.at.x[i];
            at_fault.x[29] = seen.at.fp;
            at_fault.x[30] = seen.at.lr;
            at_fault.nzcv = seen.at.cpsr & 0xf0000000u;
            copy(at_fault.v, seen.at.v, sizeof(at_fault.v));
            ok &= seen.count == 1 && (seen.signal == 11 || seen.signal == 10);
            ok &= seen.at.pc == (uint64_t)(code + (c->fault - c->code));
            if (seen.count != 1 || seen.at.pc != (uint64_t)(code + (c->fault - c->code)))
                say("faults"), say_number((uint64_t)seen.count), say(" the last at"), say_number(seen.at.pc - (uint64_t)code), say("\n");
            ok &= same("at the fault", &at_fault, &want);
            uint64_t whole = in.x[1] + (uint64_t)c->reach, told = whole + (uint64_t)(c->bad - c->at);
            // The address of the first byte that is not there, or of the access (a byte of it is not).
            if (seen.at.far != told && seen.at.far != whole && (seen.at.far & ~(0xffull << 56)) != (told & ~(0xffull << 56)) &&
                seen.at.far - whole >= 32) {
                say("address"), say_number(seen.at.far), say(", not"), say_number(told), say("\n");
                ok = 0;
            }
            if (now == FAULT_WILD) want.x[1] = base;
        } else if (seen.count) {
            ok = 0;
            say("a fault with the memory there\n");
        }
        c->does(&want, memory + 2);
        step_after(&want);
        ok &= same("at the end", &out, &want);
        for (int i = 0; i < 8; ++i) {
            result[i] = peek(at - 16 + (uint64_t)(8 * i));
            if (result[i] == memory[i]) continue;
            say("memory"), say_number((uint64_t)i), say(" is"), say_number(result[i]), say(", not"), say_number(memory[i]), say("\n");
            ok = 0;
        }
    }
    say(ok ? "ok " : "FAILED ");
    say(c->name), say(", "), say(fault_names[fault]), say(private_code ? ", private code\n" : ", shared code\n");
    failures += !ok;
}

static void d_ldr(Registers *r, uint64_t *m) { r->x[2] = m[0]; }
static void d_ldr_base(Registers *r, uint64_t *m) { r->x[1] = m[0]; }
static void d_ldrsb(Registers *r, uint64_t *m) { r->x[2] = (uint32_t)(int32_t)(int8_t)m[0]; }
static void d_str(Registers *r, uint64_t *m) { m[0] = r->x[2]; }
static void d_str_zero(Registers *r, uint64_t *m) { (void)r, m[0] &= ~0xffffffffull; }
static void d_strh(Registers *r, uint64_t *m) { m[0] = (m[0] & ~0xffffull) | (r->x[2] & 0xffffu); }
static void d_ldp(Registers *r, uint64_t *m) { r->x[2] = m[0], r->x[6] = m[1]; }
static void d_stp(Registers *r, uint64_t *m) { m[0] = r->x[2], m[1] = r->x[6]; }
static void d_ldr_q(Registers *r, uint64_t *m) { r->v[2][0] = m[0], r->v[2][1] = m[1]; }
static void d_str_q(Registers *r, uint64_t *m) { m[0] = r->v[2][0], m[1] = r->v[2][1]; }
static void d_ldp_q(Registers *r, uint64_t *m) { d_ldr_q(r, m), r->v[3][0] = m[2], r->v[3][1] = m[3]; }
static void d_stp_q(Registers *r, uint64_t *m) { d_str_q(r, m), m[2] = r->v[3][0], m[3] = r->v[3][1]; }
static void d_str_d(Registers *r, uint64_t *m) { m[0] = r->v[2][0]; }
static void d_post(Registers *r, uint64_t *m) { m[0] = r->x[2], r->x[1] += 16; }
static void d_pre(Registers *r, uint64_t *m) { r->x[2] = m[1], r->x[1] += 8; }
static void d_second_ldr(Registers *r, uint64_t *m) { r->x[6] = m[1]; }
static void d_second_str(Registers *r, uint64_t *m) { m[1] = r->x[6], m[2] = r->v[2][0], m[3] = r->v[2][1]; }
static void d_second_q(Registers *r, uint64_t *m) { m[1] = r->v[3][0], m[2] = r->v[3][1]; }
static void b_second_q(Registers *r, uint64_t *m) { m[-1] = r->v[2][0], m[0] = r->v[2][1]; }
static void d_second_stp_q(Registers *r, uint64_t *m) { d_stp_q(r, m + 2); }
static void d_far_ldr(Registers *r, uint64_t *m) { r->x[6] = m[0]; }
static void d_far_str(Registers *r, uint64_t *m) { m[0] = r->x[6]; }
static void b_far(Registers *r, uint64_t *m) { (void)m, r->x[2] = 0; } // of a page nobody wrote to there
static void d_add(Registers *r, uint64_t *m) { r->x[6] = m[0], m[0] += r->x[2]; }
static void d_cas(Registers *r, uint64_t *m) { r->x[2] = m[0]; }
static void d_stxr(Registers *r, uint64_t *m) { r->x[2] = m[0] + 1, m[0] += 1, r->x[6] = 0; }

#define ROW(name, at, bad, does, before) {#name, case_##name, fault_##name, end_##name, at, bad, does, before, 0}
#define FAR(name, at, bad, does, before, reach) \
    {#name, case_##name, fault_##name, end_##name, at, bad, does, before, reach}

static void fault_test(void) {
    const Case cases[] = {
        ROW(ldr, 64, 64, d_ldr, 0),           ROW(ldr_base, 64, 64, d_ldr_base, 0),
        ROW(ldrsb, 64, 64, d_ldrsb, 0),       ROW(ldr, -4, 0, d_ldr, 0), // across the page's start
        ROW(ldp, 64, 64, d_ldp, 0),           ROW(ldp, -8, 0, d_ldp, 0),
        ROW(ldr_q, 64, 64, d_ldr_q, 0),       ROW(ldr_q, -8, 0, d_ldr_q, 0),
        ROW(ldp_q, 64, 64, d_ldp_q, 0),       ROW(ld1, 64, 64, d_ldp_q, 0),
        ROW(pre, 64, 72, d_pre, 0),           ROW(second_ldr, -8, 0, d_second_ldr, d_ldr),
        ROW(ldxr, 64, 64, d_ldr, 0),
        FAR(up_ldr, 64, 64, d_ldr, 0, 1032),  FAR(up_ldr, -4, 0, d_ldr, 0, 1032),
        FAR(down_ldr, 64, 64, d_ldr, 0, -248), FAR(far_ldr, 64, 64, d_far_ldr, b_far, 2048),
        ROW(str, 64, 64, d_str, 0),           ROW(str, -4, 0, d_str, 0),
        ROW(str_zero, 64, 64, d_str_zero, 0), ROW(strh, 64, 64, d_strh, 0),
        ROW(stp, 64, 64, d_stp, 0),           ROW(stp, -8, 0, d_stp, 0),
        ROW(str_q, 64, 64, d_str_q, 0),       ROW(str_q, -8, 0, d_str_q, 0),
        ROW(stp_q, 64, 64, d_stp_q, 0),       ROW(stp_q, -16, 0, d_stp_q, 0),
        ROW(str_d, 64, 64, d_str_d, 0),       ROW(post, 64, 64, d_post, 0),
        ROW(second_str, -8, 0, d_second_str, d_str),
        ROW(second_q, -8, 0, d_second_q, b_second_q),
        ROW(second_stp_q, -32, 0, d_second_stp_q, d_str),
        FAR(up_str, 64, 64, d_str, 0, 1032),  FAR(up_str, -4, 0, d_str, 0, 1032),
        FAR(down_str, 64, 64, d_str, 0, -248), FAR(up_str_q, 64, 64, d_str_q, 0, 1040),
        FAR(far_str, 64, 64, d_far_str, b_far, 2048),
        ROW(add, 64, 64, d_add, 0),           ROW(cas, 64, 64, d_cas, 0),
        ROW(stxr, 64, 64, d_stxr, 0),
    };
    enum { COUNT = sizeof(cases) / sizeof(cases[0]), FIRST_STORE = 17, NO_FAULT = COUNT - 1 };
    const uint64_t moved = slide();
    for (int private_code = 0; private_code < 2; ++private_code) {
        for (int i = 0; i < COUNT; ++i) {
            Case c = cases[i];
            c.name += moved, c.code += moved, c.fault += moved, c.end += moved;
            c.does = (void (*)(Registers *, uint64_t *))((uint64_t)c.does + moved);
            if (c.did_before) c.did_before = (void (*)(Registers *, uint64_t *))((uint64_t)c.did_before + moved);
            for (Fault f = i == NO_FAULT ? FAULT_NONE : i < FIRST_STORE ? FAULT_NO_ACCESS : FAULT_READ_ONLY; f < FAULTS; ++f) {
                // Of an address half on the good page, the wild form's first access faults too.
                if (c.did_before && f == FAULT_WILD) continue;
                run_case(&c, f, private_code);
                if (f == FAULT_NONE) break;
            }
        }
        copied = 0;
    }
}

// ---- What else the page tables have to do ------------------------------------------------------------

static void fork_test(void) {
    volatile uint64_t *page = (volatile uint64_t *)map_at(0, PAGE, READ | WRITE);
    volatile uint64_t *shown = (volatile uint64_t *)call(SYS_mmap, 0, PAGE, 3, 0x1001, ~0ull, 0).value; // SHARED|ANON
    page[0] = 1, page[1] = 2;
    Result r = call(SYS_fork, 0, 0, 0, 0, 0, 0);
    if (r.second) {
        page[0] = 10; // copied for this process alone
        shown[0] = page[0] + page[1];
        (void)call(SYS_exit, page[0] == 10 ? 7 : 8, 0, 0, 0, 0, 0);
    }
    page[1] = 20;
    uint32_t status = 0;
    (void)call(SYS_wait4, r.value, (uint64_t)&status, 0, 0, 0, 0);
    check(!r.failed && status == 7 << 8 && page[0] == 1 && page[1] == 20, "a page copied on write after fork");
    check(shown[0] == 12, "the child's page kept what the parent wrote before the fork, and a shared page is one");
}

// Code that a program writes, runs, and writes again; and stores to data in the page it runs from.
static void code_test(void) {
    uint32_t *code = (uint32_t *)copies;
    volatile uint64_t *data = (volatile uint64_t *)(copies + 8192);
    uint64_t sum = 0;
    *data = 0;
    for (uint32_t i = 0; i < 200; ++i) {
        code[0] = 0xd2800000u | (i & 7u) << 5; // mov x0, #i % 8
        code[1] = 0xd65f03c0u;                // ret
        __asm__ volatile("dc cvau, %0\n dsb ish\n ic ivau, %0\n dsb ish\n isb" : : "r"(code) : "memory");
        *data += 1;
        sum += ((uint64_t(*)(void))code)();
    }
    check(sum == 700 && *data == 200, "code written again");
}

static void bus_test(const char *path) {
    Result file = call(SYS_open, (uint64_t)path, 0x0602, 0600, 0, 0, 0); // RDWR|CREAT|TRUNC
    Result r = {0, 0, 1};
    if (!file.failed && !call(SYS_ftruncate, file.value, 2 * PAGE, 0, 0, 0, 0).failed)
        r = call(SYS_mmap, 0, 2 * PAGE, 3, 1, file.value, 0); // SHARED
    check(!r.failed, "a file mapped");
    if (r.failed) return;
    volatile uint64_t *second = (volatile uint64_t *)(r.value + PAGE);
    *second = 5;
    (void)call(SYS_ftruncate, file.value, PAGE, 0, 0, 0, 0);
    seen.count = 0;
    seen.mend = MEND_MAPPING;
    seen.page = r.value + PAGE;
    uint64_t got = second[1];
    __asm__ volatile("" : : : "memory"); // the handler ran
    check(seen.count == 1 && seen.signal == 10 && got == 0, "a load past the file's end is SIGBUS");
}

__attribute__((used, noinline)) static void start(uint64_t *sp) {
    const char *const *argv = (const char *const *)(sp + 1);
    struct { uint64_t handler, trampoline; uint32_t mask, flags; } action = {address(on_fault), address(sigtramp), 0, 0x40};
    if (call(SYS_sigaction, 10, (uint64_t)&action, 0, 0, 0, 0).failed ||
        call(SYS_sigaction, 11, (uint64_t)&action, 0, 0, 0, 0).failed)
        check(0, "sigaction");
    pages = map_at(0, 3 * PAGE, READ | WRITE);
    copies = map_at(0, 4 * PAGE, READ | WRITE | EXEC);
    check(pages && copies, "mmap");
    if (sp[0] > 2) {
        bus_test(argv[2]);
    } else {
        fault_test();
        fork_test();
        code_test();
    }
    say(failures ? "FAILED\n" : "PASSED\n");
    (void)call(SYS_exit, failures ? 1 : 0, 0, 0, 0, 0, 0);
}

__asm__(".text\n .global _start\n _start:\n mov x0, sp\n and sp, x0, #-16\n b start\n");
