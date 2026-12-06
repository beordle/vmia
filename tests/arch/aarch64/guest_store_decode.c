// The stores the write watch replays (arch/aarch64/store_decode.h), against the CPU (run.sh runs
// this under qemu-aarch64, or natively on an aarch64 host): each instruction runs with every
// general and SIMD&FP register set as the case wants, the addresses it may reach in one buffer;
// what it wrote there must be what the decoder says it writes, and a pre- or post-indexed form's
// base register must end as the decoder says. The assembler encodes the cases (`cases` below);
// the ones the decoder must refuse are only decoded.

#include "arch/aarch64/store_decode.h"
#include "check.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

typedef struct {
    uint64_t x[31];
    uint64_t sp;
    unsigned char v[32][16];
} Regs;
_Static_assert(sizeof(Regs) == 256 + 512, "the layout store_run loads");

Regs store_regs_in, store_regs_out;
uint64_t store_host_sp;
uintptr_t store_entry;
void store_run(void);
void store_back(void);

// Loads every register but x16 and x17 from store_regs_in and branches to store_entry, whose
// instruction is followed by a branch to store_back, which stores them into store_regs_out.
__asm__(".text\n"
        ".globl store_run\n"
        "store_run:\n"
        "    stp x29, x30, [sp, #-160]!\n"
        "    stp x19, x20, [sp, #16]\n stp x21, x22, [sp, #32]\n stp x23, x24, [sp, #48]\n"
        "    stp x25, x26, [sp, #64]\n stp x27, x28, [sp, #80]\n stp d8, d9, [sp, #96]\n"
        "    stp d10, d11, [sp, #112]\n stp d12, d13, [sp, #128]\n stp d14, d15, [sp, #144]\n"
        "    adrp x17, store_host_sp\n add x17, x17, :lo12:store_host_sp\n mov x16, sp\n str x16, [x17]\n"
        "    adrp x17, store_regs_in\n add x17, x17, :lo12:store_regs_in\n"
        "    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n"
        "    ldr q\\n, [x17, #256 + 16 * \\n]\n"
        "    .endr\n"
        "    ldr x16, [x17, #248]\n mov sp, x16\n"
        "    ldp x0, x1, [x17]\n ldp x2, x3, [x17, #16]\n ldp x4, x5, [x17, #32]\n ldp x6, x7, [x17, #48]\n"
        "    ldp x8, x9, [x17, #64]\n ldp x10, x11, [x17, #80]\n ldp x12, x13, [x17, #96]\n"
        "    ldp x14, x15, [x17, #112]\n ldr x18, [x17, #144]\n ldp x19, x20, [x17, #152]\n"
        "    ldp x21, x22, [x17, #168]\n ldp x23, x24, [x17, #184]\n ldp x25, x26, [x17, #200]\n"
        "    ldp x27, x28, [x17, #216]\n ldp x29, x30, [x17, #232]\n"
        "    adrp x16, store_entry\n ldr x16, [x16, :lo12:store_entry]\n"
        "    br x16\n"
        ".globl store_back\n"
        "store_back:\n"
        "    adrp x17, store_regs_out\n add x17, x17, :lo12:store_regs_out\n"
        "    stp x0, x1, [x17]\n stp x2, x3, [x17, #16]\n stp x4, x5, [x17, #32]\n stp x6, x7, [x17, #48]\n"
        "    stp x8, x9, [x17, #64]\n stp x10, x11, [x17, #80]\n stp x12, x13, [x17, #96]\n"
        "    stp x14, x15, [x17, #112]\n str x18, [x17, #144]\n stp x19, x20, [x17, #152]\n"
        "    stp x21, x22, [x17, #168]\n stp x23, x24, [x17, #184]\n stp x25, x26, [x17, #200]\n"
        "    stp x27, x28, [x17, #216]\n stp x29, x30, [x17, #232]\n mov x16, sp\n str x16, [x17, #248]\n"
        "    adrp x17, store_host_sp\n ldr x16, [x17, :lo12:store_host_sp]\n mov sp, x16\n"
        "    ldp x19, x20, [sp, #16]\n ldp x21, x22, [sp, #32]\n ldp x23, x24, [sp, #48]\n"
        "    ldp x25, x26, [sp, #64]\n ldp x27, x28, [sp, #80]\n ldp d8, d9, [sp, #96]\n"
        "    ldp d10, d11, [sp, #112]\n ldp d12, d13, [sp, #128]\n ldp d14, d15, [sp, #144]\n"
        "    ldp x29, x30, [sp], #160\n"
        "    ret\n");

// The cases, encoded by the assembler: stores the decoder takes, then (after `refused`) what it
// must refuse. x9, x10 and x11 are small offsets (3, -2 as a W register, 5); every other register
// points into the buffer.
extern const uint32_t cases[], cases_refused[], cases_end[];
__asm__(".section .rodata\n"
        ".balign 4\n"
        ".globl cases\n"
        "cases:\n"
        "    str x0, [x1]\n str w0, [x1, #4]\n strh w2, [x3, #6]\n strb w4, [x5, #1]\n str x6, [x7, #1000]\n"
        "    stur x0, [x1, #-3]\n stur w2, [x3, #255]\n str x0, [x1, #16]!\n str x0, [x1], #-16\n"
        "    strb w0, [x1, #-1]!\n strh w0, [x1], #2\n sttr w0, [x2, #-5]\n sttrb w3, [x2, #7]\n"
        "    str x0, [x1, x9]\n str x0, [x1, x9, lsl #3]\n str w0, [x1, w10, sxtw]\n str w0, [x1, w10, sxtw #2]\n"
        "    str x0, [x1, w9, uxtw #3]\n strb w0, [x1, x9]\n strh w0, [x1, x9, lsl #1]\n str x0, [x1, x10, sxtx]\n"
        "    str xzr, [x1]\n str wzr, [x1, #8]\n str x30, [x29, #16]\n str x28, [x19, #-8]!\n"
        "    stp x0, x2, [x1]\n stp w0, w2, [x1, #-8]\n stp x0, x2, [x1, #32]!\n stp x0, x2, [x1], #-32\n"
        "    stnp x0, x2, [x1, #16]\n stnp w3, w4, [x5, #-4]\n stp xzr, xzr, [x1, #-16]\n"
        "    str b0, [x1]\n str h1, [x1, #2]\n str s2, [x1, #4]\n str d3, [x1, #8]\n str q4, [x1, #16]\n"
        "    stur q5, [x1, #-1]\n stur d31, [x2, #3]\n str q6, [x1, #32]!\n str s7, [x1], #-4\n"
        "    str q7, [x1, x9, lsl #4]\n str d8, [x1, x9]\n str b9, [x1, x11]\n"
        "    stp s0, s1, [x1]\n stp d2, d3, [x1, #16]\n stp q4, q5, [x1, #-32]!\n stp q6, q7, [x1], #32\n"
        "    stnp q30, q31, [x2, #64]\n"
        "    str x0, [sp, #8]\n stp x0, x1, [sp, #-16]!\n str q0, [sp], #16\n"
        ".globl cases_refused\n"
        "cases_refused:\n"
        "    ldr x0, [x1]\n ldrb w0, [x1, #1]\n ldur q0, [x1, #-1]\n ldp x0, x2, [x1]\n ldrsw x0, [x1]\n"
        "    stxr w2, x0, [x1]\n stlxr w2, x0, [x1]\n stlr x0, [x1]\n .inst 0xf8220020 // ldadd x2, x0, [x1]\n .inst 0xf8228020 // swp x2, x0, [x1]\n"
        "    st1 {v0.16b}, [x1]\n dc zva, x1\n prfm pldl1keep, [x1]\n prfum pldl1keep, [x1, #-1]\n"
        "    add x0, x1, x2\n b .\n"
        ".globl cases_end\n"
        "cases_end:\n"
        ".text\n");

enum { MEMORY = 8192, MIDDLE = 4096, CODE_BYTES = 4096, SLOT_WORDS = 6 };
static uint32_t *code;
static unsigned char *memory;

static void set_registers(uint64_t seed) {
    for (int r = 0; r < 31; ++r) store_regs_in.x[r] = (uintptr_t)memory + MIDDLE + (uint64_t)r * 24 + (seed & 7);
    store_regs_in.x[0] = UINT64_C(0x8877665544332211) ^ seed;
    store_regs_in.x[9] = 3;
    store_regs_in.x[10] = (uint64_t)-2;
    store_regs_in.x[11] = 5;
    store_regs_in.sp = (uintptr_t)memory + MIDDLE - 512;
    for (int v = 0; v < 32; ++v)
        for (int b = 0; b < 16; ++b) store_regs_in.v[v][b] = (unsigned char)(v * 16 + b + seed);
}

static AArch64StoreRegs decoder_regs(void) {
    AArch64StoreRegs regs = {.sp = store_regs_in.sp, .v = (const unsigned char (*)[16])store_regs_in.v};
    memcpy(regs.x, store_regs_in.x, sizeof(regs.x));
    return regs;
}

static void run_case(uint32_t insn, uint64_t seed, const uint32_t *entry) {
    set_registers(seed);
    memset(memory, 0xa5, MEMORY);
    store_entry = (uintptr_t)entry;

    AArch64StoreRegs regs = decoder_regs();
    ArchStore store;
    int decoded = !aarch64_store_decode(insn, &regs, &store);
    store_run();
    if (!decoded) {
        fprintf(stderr, "refused a store: %08x\n", insn);
        ++check_failures;
        return;
    }
    CHECK_EQ(store.length, 4);
    unsigned char expected[MEMORY];
    memset(expected, 0xa5, MEMORY);
    uint64_t offset = store.address - (uintptr_t)memory;
    CHECK(offset < MEMORY && store.size <= MEMORY - offset);
    if (offset < MEMORY && store.size <= MEMORY - offset) memcpy(expected + offset, store.bytes, store.size);
    if (memcmp(expected, memory, MEMORY)) {
        fprintf(stderr, "store differs: %08x (decoded: %u bytes at +%lld)\n", insn, store.size, (long long)offset);
        ++check_failures;
    }
    // The registers the instruction changes: only a writeback's base.
    for (int r = 0; r < 31; ++r) {
        if (r == 16 || r == 17) continue;
        uint64_t want = store.writeback == r ? store.writeback_value : store_regs_in.x[r];
        if (store_regs_out.x[r] != want) {
            fprintf(stderr, "%08x: x%d is %#llx, expected %#llx\n", insn, r, (unsigned long long)store_regs_out.x[r],
                    (unsigned long long)want);
            ++check_failures;
        }
    }
    uint64_t want_sp = store.writeback == 31 ? store.writeback_value : store_regs_in.sp;
    if (store_regs_out.sp != want_sp) {
        fprintf(stderr, "%08x: sp is %#llx, expected %#llx\n", insn, (unsigned long long)store_regs_out.sp,
                (unsigned long long)want_sp);
        ++check_failures;
    }
}

int main(void) {
    code = mmap(NULL, CODE_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memory = mmap(NULL, MEMORY, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (code == MAP_FAILED || memory == MAP_FAILED) return 2;
    // Give every native store its own slot. Reusing a just-executed address
    // made the CPU reference intermittently report the preceding store.
    uint32_t *next = code;
    for (const uint32_t *insn = cases; insn < cases_refused; ++insn) {
        if ((size_t)(next - code) + SLOT_WORDS > CODE_BYTES / sizeof(*code)) return 2;
        next[0] = *insn;
        next[1] = 0x58000071u; // ldr x17, #12 (the aligned literal at word 4)
        next[2] = 0xd61f0220u; // br x17
        uint64_t back = (uintptr_t)store_back;
        memcpy(next + 4, &back, sizeof(back));
        next += SLOT_WORDS;
    }
    __builtin___clear_cache((char *)code, (char *)next);
    if (mprotect(code, CODE_BYTES, PROT_READ | PROT_EXEC)) return 2;

    int taken = 0, refused = 0;
    for (const uint32_t *insn = cases; insn < cases_refused; ++insn, ++taken)
        for (uint64_t seed = 0; seed < 4; ++seed) run_case(*insn, seed, code + taken * SLOT_WORDS);
    for (const uint32_t *insn = cases_refused; insn < cases_end; ++insn, ++refused) {
        set_registers(0);
        AArch64StoreRegs regs = decoder_regs();
        ArchStore store;
        if (!aarch64_store_decode(*insn, &regs, &store)) {
            fprintf(stderr, "took what it must refuse: %08x\n", *insn);
            ++check_failures;
        }
    }
    printf("%d stores against the CPU, %d refused\n", taken, refused);
    return check_result();
}
