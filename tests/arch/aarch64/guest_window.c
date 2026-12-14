// The window mode of the aarch64 translator (runtime/arch/aarch64/shadow_emit.c, "Guest windows"),
// against the code it emits without it, on an aarch64 CPU (run.sh: under qemu-aarch64 as several
// CPUs), as tests/arch/x86_64/test_window.c does for x86-64. Each case is a few guest instructions,
// most of them one random load, store, pair, exclusive, atomic, SIMD structure access or use of SP
// as a value, run once translated without the mode, with guest memory at the guest's own
// addresses, and once in a window, with the same memory at the window's base (x27) + those
// addresses and SP the host address of the guest's stack (arch/window.h). Both runs start from the
// same registers and memory, and must end with the same registers (SP the guest's, from the
// window's host address), the same memory, or the same fault. Each window mode runs: the 64-bit
// one and the chunked one (tables made here, its two regions at host slots of their own) with the
// guest's memory below 4 GiB and above, the 4 GiB one below. Then what only a window does: the
// 4 GiB mode keeps an address beyond 4 GiB in the window, a chunked one faults at an address no
// chunk holds, a 32-bit write of WSP traps; and that an exclusive pair in a window succeeds. A case
// with a store-exclusive that differs runs again (compare_case_again): a real CPU may lose the
// exclusive monitor now and then, which qemu never does.

#include "arch/aarch64/insn_isa.h"
#include "arch/aarch64/shadow_emit.h"
#include "check.h"

#include <setjmp.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum {
    NOP = 0xd503201fu, SVC = 0xd4000001u, CLREX = 0xd503305fu, BANK_BYTES = 1 << 20,
    REGION = 1 << 18,  // the guest's memory, from `guest`
    CODE = 0x1000,     // offsets in it: the page of guest code, which LDR literal reaches into the rest
    MID = 0x10000,     // where the registers that hold pointers point, +-4 KiB
    STACK = 0x30000,   // the guest's stack pointer
    MAX_CODE = 8,
    CASES = 1500,      // of each mode
};
enum { STOPPED_SVC = 1, STOPPED_TRAP = 2, STOPPED_FAULT = 3 };

static const uint64_t LOW = UINT64_C(0x10000000), HIGH = UINT64_C(0x210000000);
static const uintptr_t BASE = (uintptr_t)UINT64_C(0x1000000000); // the window's, 4 GiB aligned
static const GuestWindow window = {.base = (uintptr_t)UINT64_C(0x1000000000), .size = UINT64_C(1) << 36};
// The chunked window: chunks of 16 MiB, LOW's and HIGH's at host slots of their own (each with the
// chunks next to it, where SP's arithmetic may take it), every other chunk at none.
enum { SHIFT = 24 };
static const uintptr_t SLOT[2] = {(uintptr_t)UINT64_C(0x5501000000), (uintptr_t)UINT64_C(0x4403000000)};
static GuestWindow chunked;

static AArch64ThreadState state;
static _Alignas(16) unsigned char dispatch_stack[1 << 16];
static AArch64ShadowPage *table[FN_TABLE_SIZE];
static unsigned char *bank;
static sigjmp_buf back;
static volatile int fault_signal;
static uint64_t stop_pc, stop_kind;
static GuestCpuModel host, lse;
static GuestIsaPolicy enforce_lse;

static void unexpected(const char *what) {
    fprintf(stderr, "guest_window: unexpected %s\n", what);
    exit(2);
}

// Built with ENGINE_THREADED=1 (run.sh, guest_window.threaded): both runs of a case in the threaded
// tier (arch/aarch64/threaded.h), whose window arithmetic is held to the same contract.
#ifndef ENGINE_THREADED
#define ENGINE_THREADED 0
#endif
#if ENGINE_THREADED
#include "arch/aarch64/threaded.h"
static const AArch64ThreadedOp *threaded_ops;
static uint64_t threaded_unit;
const AArch64ThreadedOp *aarch64_shadow_threaded_lookup(AArch64ThreadState *s, uint64_t pc) {
    (void)s;
    if (pc - threaded_unit >= FN_CODE_SIZE || (pc & 3)) unexpected("a branch out of the unit");
    return threaded_ops + (pc - threaded_unit) / 4;
}
#endif

uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *s, uint64_t pc) {
    (void)s, (void)pc;
    unexpected("indirect branch");
    return 0;
}
uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *s, uintptr_t site, uint64_t pc) {
    (void)s, (void)site, (void)pc;
    unexpected("branch out of the page");
    return 0;
}
uintptr_t aarch64_shadow_resolve_learn(AArch64ThreadState *s, uintptr_t site, uint64_t pc) {
    (void)s, (void)site, (void)pc;
    unexpected("indirect branch");
    return 0;
}
uintptr_t aarch64_shadow_handle_async_signal(AArch64ThreadState *s, uint64_t pc) {
    (void)s, (void)pc;
    unexpected("signal");
    return 0;
}
uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *s, uint64_t next_pc) {
    (void)s;
    stop_pc = next_pc;
    siglongjmp(back, STOPPED_SVC);
}
uintptr_t aarch64_shadow_handle_trap(AArch64ThreadState *s, uint64_t pc, uint64_t kind) {
    (void)s;
    stop_pc = pc;
    stop_kind = kind;
    siglongjmp(back, STOPPED_TRAP);
}

// A fault of the guest's instruction (on the alternate stack: the guest's is in its memory, which
// the runs compare).
static void on_fault(int signal) {
    fault_signal = signal;
    siglongjmp(back, STOPPED_FAULT);
}

static uint64_t rng = 0x9e3779b97f4a7c15u;
static uint64_t next_random(void) {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return rng;
}
static unsigned rnd(unsigned n) { return (unsigned)(next_random() % n); }

static uint64_t *reg_slot(int n) {
    switch (n) {
    case 18: return &state.virt_x[0];
    case 26: return &state.virt_x[1];
    case 27: return &state.virt_x[2];
    case 28: return &state.virt_x[3];
    default: return &state.saved_x[n];
    }
}

// What a run leaves.
typedef struct {
    int stopped, signal;
    uint64_t kind, pc, x[31], sp, nzcv;
    unsigned char v[32][16];
} Outcome;

// The registers both runs of a case start from: x0, x2, .. x30 point near MID (x18, x26 and x28
// among them), x1, x3, .. x29 hold small numbers (x27 among them), which a register offset adds.
static struct {
    uint64_t x[31], nzcv;
    unsigned char v[32][16];
} start;

static void random_registers(uint64_t guest) {
    for (int n = 0; n < 31; ++n)
        start.x[n] = n & 1 ? rnd(512) : guest + MID + (uint64_t)(int64_t)((int)rnd(129) - 64) * 64;
    start.nzcv = (uint64_t)rnd(16) << 28;
    for (int r = 0; r < 32; ++r)
        for (int b = 0; b < 16; ++b) start.v[r][b] = (unsigned char)next_random();
}

static uint32_t code[MAX_CODE];
static size_t code_count;
static const GuestIsaPolicy *case_policy;

// Runs the case's code (after CLREX, then SVC) from `start` in guest memory `memory`, which is at
// guest address `guest`, translated for `mode` (AARCH64_WINDOW_*).
static void run(int mode, uint64_t guest, unsigned char *memory, Outcome *out) {
    uint32_t *page = (uint32_t *)(memory + CODE);
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) page[w] = NOP;
    page[0] = CLREX;
    memcpy(page + 1, code, code_count * sizeof(code[0]));
    page[1 + code_count] = SVC;
    uintptr_t shadow = (uintptr_t)bank + FN_BANK_HEADER_SIZE;
    AArch64TranslateRequest request = {
        .source = page, .guest_page = guest + CODE, .bank_base = (uintptr_t)bank, .shadow_base = shadow,
        .immutable = 1, .cpu = &lse, .isa = case_policy, .window = mode, .window_shift = SHIFT,
    };
    AArch64TranslateResult result;
#if ENGINE_THREADED
    if (aarch64_threaded_translate_page(&request, &result)) unexpected("translation failure");
#else
    if (aarch64_translate_page(&request, &result)) unexpected("translation failure");
#endif
    if (FN_BANK_HEADER_SIZE + result.code_bytes > BANK_BYTES) unexpected("full bank");
    memcpy((void *)shadow, result.code, result.code_bytes);
    __builtin___clear_cache((char *)shadow, (char *)shadow + result.code_bytes);
    uintptr_t entry = shadow + aarch64_offset_bytes(&result.offsets, 0);
    free(result.code);
    aarch64_offset_map_free(result.offsets);
    free(result.stub_pcs);

    memset(&state, 0, sizeof(state));
    for (int n = 0; n < 31; ++n) *reg_slot(n) = start.x[n];
    state.saved_nzcv = start.nzcv;
    memcpy(state.saved_v, start.v, sizeof(start.v));
    int is_chunked = mode == AARCH64_WINDOW_CHUNKED;
    state.window = is_chunked ? &chunked : mode ? &window : NULL;
    state.fixed_bias = is_chunked ? (uintptr_t)chunked.delta : mode ? BASE : 0;
    aarch64_set_guest_sp(&state, guest + STACK);
    state.dispatch_sp = dispatch_stack + sizeof(dispatch_stack);
    state.table_base = (uintptr_t)table;
    fault_signal = 0;
    int stopped = sigsetjmp(back, 1);
#if ENGINE_THREADED
    threaded_ops = (const AArch64ThreadedOp *)entry;
    threaded_unit = guest + CODE;
    state.threaded.pc = guest + CODE;
    if (!stopped) aarch64_shadow_enter_asm(&state, (uintptr_t)aarch64_threaded_entry);
#else
    if (!stopped) aarch64_shadow_enter_asm(&state, entry);
#endif

    memset(out, 0, sizeof(*out));
    out->stopped = stopped;
    out->signal = fault_signal;
    if (stopped == STOPPED_FAULT) return; // its registers are the host's, at the fault
    out->kind = stopped == STOPPED_TRAP ? stop_kind : 0;
    out->pc = stop_pc - guest; // where in the page
    for (int n = 0; n < 31; ++n) out->x[n] = *reg_slot(n);
    out->sp = aarch64_guest_sp(&state);
    out->nzcv = state.saved_nzcv;
    memcpy(out->v, state.saved_v, sizeof(out->v));
}

// ---- The cases --------------------------------------------------------------------------------

static unsigned pointer_reg(void) { return rnd(8) ? rnd(16) * 2 : 31; } // an even one, or SP
static unsigned index_reg(void) { return rnd(16) ? rnd(15) * 2 + 1 : 31; } // an odd one, or XZR
static unsigned any_reg(void) { return rnd(32); }

// Directed sequences: SP as a value and as a base, mixed; registers of the engine's.
static const struct {
    size_t count;
    uint32_t words[MAX_CODE];
} sequences[] = {
    {3, {0x910003fdu, 0xf81f83a1u, 0xf85f83e0u}},               // mov x29, sp; stur x1, [x29, #-8]; ldur x0, [sp, #-8]
    {4, {0x910083e0u, 0xa9400c02u, 0xa9810be3u, 0x910003e4u}},  // add x0, sp, #32; ldp; stp [sp, #16]!; mov x4, sp
    {5, {0x910003e5u, 0xd10103ffu, 0x910000bfu, 0xeb2563ffu, 0x9a9f17e6u}}, // mov x5, sp; sub sp; mov sp, x5; cmp sp, x5; cset
    {3, {0x927cec5fu, 0xf90003e1u, 0x910003e3u}},               // and sp, x2, #~15; str x1, [sp]; mov x3, sp
    {3, {0xab214be7u, 0xcb2163ffu, 0x910003e8u}},               // adds x7, sp, w1, uxtw #2; sub sp, sp, x1; mov x8, sp
    {3, {0xc85f7c40u, 0x91000400u, 0xc8017c40u}},               // ldxr x0, [x2]; add x0, x0, #1; stxr w1, x0, [x2]
    {3, {0x910083fau, 0xf940035bu, 0xf900039bu}},               // add x26, sp, #32; ldr x27, [x26]; str x27, [x28]
    {3, {0x9100035fu, 0xf94003e0u, 0x910023e1u}},               // mov sp, x26; ldr x0, [sp]; add x1, sp, #8
    {2, {0x4cdfa040u, 0x4c008840u}},                            // ld1 {v0.16b, v1.16b}, [x2], #32; st2 {..}, [x2]
    {2, {0x885fff43u, 0x8805ff43u}},                            // ldaxr w3, [x26]; stlxr w5, w3, [x26]
    {3, {0x910003fcu, 0xa9bf0780u, 0xf85f03e2u}},               // mov x28, sp; stp x0, x1, [x28, #-16]!; ldur x2, [sp, #-16]
};

enum {
    KIND_UNSIGNED, KIND_IMM9, KIND_REGISTER, KIND_PAIR, KIND_EXCLUSIVE, KIND_ORDERED, KIND_ATOMIC, KIND_CAS,
    KIND_RCPC, KIND_STRUCT, KIND_LITERAL, KIND_SP, KIND_DC_ZVA, KIND_SEQUENCE, KINDS,
};
static const char *const kind_names[KINDS] = {
    "unsigned offset", "imm9 (unscaled, pre, post, unprivileged)", "register offset", "pair",
    "exclusive", "acquire, release", "atomic", "cas, casp", "ldapur, stlur", "simd structures",
    "literal", "sp as a value", "dc zva", "sequences",
};

// A random case of `kind` in code[].
static void random_case(int kind) {
    unsigned size = rnd(4), vec = rnd(2), opc = rnd(4), rt = any_reg(), rn = pointer_reg();
    code_count = 1;
    case_policy = &enforce_lse;
    switch (kind) {
    case KIND_UNSIGNED:
        code[0] = 0x39000000u | size << 30 | vec << 26 | opc << 22 | rnd(4096) << 10 | rn << 5 | rt;
        break;
    case KIND_IMM9: {
        unsigned mode = rnd(4);
        if ((mode & 1) && !vec && rt == rn) rt ^= 1; // a writeback of the register it loads or stores
        code[0] = 0x38000000u | size << 30 | vec << 26 | opc << 22 | rnd(512) << 12 | mode << 10 | rn << 5 | rt;
        break;
    }
    case KIND_REGISTER: {
        static const unsigned options[4] = {2, 3, 6, 7};
        code[0] = 0x38200800u | size << 30 | vec << 26 | opc << 22 | index_reg() << 16 | options[rnd(4)] << 13 |
                  rnd(2) << 12 | rn << 5 | rt;
        break;
    }
    case KIND_PAIR: {
        unsigned mode = rnd(4), load = rnd(2), rt2 = any_reg();
        opc = rnd(3);
        if (!vec && opc == 1) load = 1; // not STGP
        if (load && rt == rt2) rt2 ^= 1;
        if ((mode & 1) && !vec && rn != 31) {
            if (rt == rn) rt ^= 1;
            if (rt2 == rn) rt2 ^= 1;
            if (load && rt == rt2) rt2 = rn + 3 < 31 ? rn + 3 : 1;
        }
        code[0] = 0x28000000u | opc << 30 | vec << 26 | mode << 23 | load << 22 | rnd(128) << 15 | rt2 << 10 | rn << 5 |
                  rt;
        break;
    }
    case KIND_EXCLUSIVE: {
        // A load-exclusive, single or pair, and its store-exclusive.
        unsigned pair = rnd(2), o0 = rnd(2), rt2 = any_reg(), rs = any_reg();
        if (pair) size = 2 + rnd(2);
        // Not the base: the store's address would be no address, which a chunked window faults at
        // where an ordinary store-exclusive fails without one.
        if (rt == rn) rt ^= 1;
        while (rt2 == rt || rt2 == rn) rt2 = (rt2 + 1) & 31;
        while (rs == rt || rs == rt2 || rs == rn) rs = (rs + 1) & 31;
        uint32_t load = pair ? 0x887f0000u | (size & 1) << 30 | rt2 << 10 : 0x085f7c00u | size << 30;
        uint32_t store = pair ? 0x88200000u | (size & 1) << 30 | rt2 << 10 : 0x08007c00u | size << 30;
        code[0] = load | o0 << 15 | rn << 5 | rt;
        code[1] = 0x91000400u | rt << 5 | rt; // add xt, xt, #1
        if (rt == 31) code[1] = NOP;
        code[2] = store | rs << 16 | o0 << 15 | rn << 5 | rt;
        code_count = 3;
        break;
    }
    case KIND_ORDERED: {
        static const uint32_t ops[3] = {0x08dffc00u, 0x089ffc00u, 0x38bfc000u}; // ldar stlr ldapr
        code[0] = ops[rnd(3)] | size << 30 | rn << 5 | rt;
        break;
    }
    case KIND_ATOMIC: {
        unsigned o3 = rnd(4) == 0, atomic_opc = o3 ? 0 : rnd(8);
        code[0] = 0x38200000u | size << 30 | rnd(2) << 23 | rnd(2) << 22 | any_reg() << 16 | o3 << 15 |
                  atomic_opc << 12 | rn << 5 | rt;
        break;
    }
    case KIND_CAS:
        if (rnd(2)) {
            code[0] = 0x08a07c00u | size << 30 | rnd(2) << 22 | any_reg() << 16 | rnd(2) << 15 | rn << 5 | rt;
        } else {
            unsigned rs = rnd(15) * 2, rt_pair = rnd(15) * 2;
            code[0] = 0x08207c00u | rnd(2) << 30 | rnd(2) << 22 | rs << 16 | rnd(2) << 15 | rn << 5 | rt_pair;
        }
        break;
    case KIND_RCPC: // LDAPUR, STLUR: FEAT_LRCPC2, which the model lacks: the host's, where it has it
        case_policy = NULL;
        // Offsets from 0 up: qemu 8.2 runs a negative one 4 KiB off (test_window.c checks what the
        // 4 GiB mode emits for one, the SUB of LDUR's).
        code[0] = 0x19000000u | size << 30 | opc << 22 | rnd(256) << 12 | rn << 5 | rt;
        break;
    case KIND_STRUCT: {
        unsigned post = rnd(2), rm = post ? (rnd(2) ? 31 : index_reg()) : 0;
        if (rnd(2)) {
            static const unsigned opcodes[7] = {0, 2, 4, 6, 7, 8, 10};
            code[0] = 0x0c000000u | rnd(2) << 30 | post << 23 | rnd(2) << 22 | rm << 16 | opcodes[rnd(7)] << 12 |
                      size << 10 | rn << 5 | rt;
        } else {
            code[0] = 0x0d000000u | rnd(2) << 30 | post << 23 | rnd(2) << 22 | rnd(2) << 21 | rm << 16 |
                      rnd(8) << 13 | rnd(2) << 12 | size << 10 | rn << 5 | rt;
        }
        break;
    }
    case KIND_LITERAL: {
        int64_t words = (int64_t)rnd(0xc400) - 0x400; // in the guest's memory
        code[0] = 0x18000000u | rnd(3) << 30 | vec << 26 | ((uint32_t)words & 0x7ffffu) << 5 | rt;
        break;
    }
    case KIND_SP: {
        unsigned rd = rnd(2) ? 31 : any_reg(), from = rnd(2) ? 31 : pointer_reg(), sf = rnd(2), flags = rnd(2);
        if (rd == 31 && !flags) sf = 1; // a 32-bit write of WSP traps in a window (below)
        switch (rnd(3)) {
        case 0: // ADD, SUB (immediate)
            code[0] = 0x11000000u | sf << 31 | rnd(2) << 30 | flags << 29 | rnd(2) << 22 | rnd(4096) << 10 |
                      from << 5 | rd;
            break;
        case 1: // ADD, SUB (extended register)
            code[0] = 0x0b200000u | sf << 31 | rnd(2) << 30 | flags << 29 | index_reg() << 16 | rnd(8) << 13 |
                      rnd(5) << 10 | from << 5 | rd;
            break;
        default: { // AND (immediate) to SP: #~(2^k - 1) (an ORR or EOR's is no address: a chunked
                   // window faults at once, where it looks the chunk up)
            unsigned k = 4 + rnd(8);
            code[0] = 0x92400000u | (64 - k) << 16 | (63 - k) << 10 | pointer_reg() % 31 << 5 | 31;
            break;
        }
        }
        break;
    }
    case KIND_DC_ZVA:
        code[0] = 0xd50b7420u | (rn == 31 ? 2 : rn); // dc zva, x<rn>
        break;
    case KIND_SEQUENCE: {
        size_t s = rnd(sizeof(sequences) / sizeof(sequences[0]));
        code_count = sequences[s].count;
        memcpy(code, sequences[s].words, code_count * sizeof(code[0]));
        break;
    }
    }
}

// ---- The runs ---------------------------------------------------------------------------------

static unsigned char start_memory[REGION];
// Below 4 GiB, above: guest memory at its own address, in the linear window, in the chunked one.
static unsigned char *ordinary_memory[2], *linear_memory[2], *chunk_memory[2];

static unsigned char **window_memory_of(int mode) {
    return mode == AARCH64_WINDOW_CHUNKED ? chunk_memory : linear_memory;
}

static unsigned char *map_at(uint64_t at) {
    void *p = mmap((void *)(uintptr_t)at, REGION, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                   -1, 0);
    if (p != (void *)(uintptr_t)at) unexpected("mapping");
    return p;
}

// The chunked window's tables (arch/window.h): reserved whole, with only the pages of the entries
// set here made; every other entry of those pages is GUEST_WINDOW_NO_CHUNK, and the rest of the
// tables faults.
static uint8_t chunk_ready[((UINT64_C(1) << (GUEST_WINDOW_HOST_BITS - SHIFT)) + GUEST_WINDOW_DELTA_ENTRIES) * 8 >> 12];

static void set_entry(int64_t *table, uint64_t index, int64_t value) {
    uintptr_t page = ((uintptr_t)&table[index] - (uintptr_t)chunked.reverse) >> 12;
    if (!chunk_ready[page]) {
        int64_t *first = (int64_t *)((uintptr_t)chunked.reverse + (page << 12));
        if (mprotect(first, 4096, PROT_READ | PROT_WRITE)) unexpected("table page");
        for (int i = 0; i < 512; ++i) first[i] = GUEST_WINDOW_NO_CHUNK;
        chunk_ready[page] = 1;
    }
    table[index] = value;
}

static void make_chunked(void) {
    uint64_t reverse_entries = UINT64_C(1) << (GUEST_WINDOW_HOST_BITS - SHIFT);
    size_t bytes = (size_t)((reverse_entries + GUEST_WINDOW_DELTA_ENTRIES) * 8);
    void *tables = mmap(NULL, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (tables == MAP_FAILED) unexpected("tables");
    chunked = (GuestWindow){
        .size = UINT64_C(1) << GUEST_WINDOW_ADDRESS_BITS, .reverse = tables,
        .delta = (const int64_t *)tables + reverse_entries, .ready = chunk_ready, .page_shift = 12, .shift = SHIFT,
    };
    for (int high = 0; high < 2; ++high) {
        uint64_t guest = high ? HIGH : LOW;
        int64_t delta = (int64_t)(SLOT[high] - guest);
        for (int64_t next = -1; next <= 1; ++next) {
            set_entry((int64_t *)chunked.delta, (guest >> SHIFT) + (uint64_t)next, delta);
            set_entry((int64_t *)chunked.reverse, (SLOT[high] >> SHIFT) + (uint64_t)next, -delta);
        }
        chunk_memory[high] = map_at(SLOT[high]);
    }
}

static int printed, last_stopped, quiet;

static void report(const char *mode, const char *what, const Outcome *a, const Outcome *b) {
    if (quiet || ++printed > 20) return;
    fprintf(stderr, "%s:", mode);
    for (size_t i = 0; i < code_count; ++i) fprintf(stderr, " %08x", code[i]);
    fprintf(stderr, ": %s (stopped %d/%d, signal %d/%d)\n", what, a->stopped, b->stopped, a->signal, b->signal);
}

// One case: run ordinarily and in the window, and compare.
static int compare_case(const char *name, int mode, int high) {
    uint64_t guest = high ? HIGH : LOW;
    unsigned char *memory = window_memory_of(mode)[high];
    Outcome ordinary, windowed;
    memcpy(ordinary_memory[high], start_memory, REGION);
    run(AARCH64_WINDOW_NONE, guest, ordinary_memory[high], &ordinary);
    memcpy(memory, start_memory, REGION);
    run(mode, guest, memory, &windowed);
    last_stopped = ordinary.stopped;
    if (ordinary.stopped != windowed.stopped || ordinary.signal != windowed.signal) {
        report(name, "stopped differently", &ordinary, &windowed);
        return 0;
    }
    if (memcmp(ordinary_memory[high], memory, REGION)) {
        report(name, "memory differs", &ordinary, &windowed);
        size_t at = 0;
        while (ordinary_memory[high][at] == memory[at]) ++at;
        if (!quiet && printed <= 20)
            fprintf(stderr, "    first at %#zx: %02x / %02x\n", at, ordinary_memory[high][at], memory[at]);
        return 0;
    }
    if (ordinary.stopped == STOPPED_FAULT) return 1;
    if (ordinary.kind != windowed.kind || ordinary.pc != windowed.pc || ordinary.sp != windowed.sp ||
        ordinary.nzcv != windowed.nzcv || memcmp(ordinary.v, windowed.v, sizeof(ordinary.v))) {
        report(name, "pc, sp, nzcv or v differ", &ordinary, &windowed);
        if (!quiet && printed <= 20)
            fprintf(stderr, "    sp %#llx / %#llx\n", (unsigned long long)ordinary.sp, (unsigned long long)windowed.sp);
        return 0;
    }
    for (int n = 0; n < 31; ++n) {
        if (ordinary.x[n] == windowed.x[n]) continue;
        report(name, "registers differ", &ordinary, &windowed);
        if (!quiet && printed <= 20)
            fprintf(stderr, "    x%d %#llx / %#llx\n", n, (unsigned long long)ordinary.x[n],
                    (unsigned long long)windowed.x[n]);
        return 0;
    }
    return 1;
}

// Whether the case has a store-exclusive (STXR, STLXR, STXP, STLXP and their byte and halfword
// forms). One may fail on a real CPU without a cause in the code: the architecture lets the
// exclusive monitor be lost at any time (an interrupt, the hypervisor of a cloud machine), and code
// that uses one retries. qemu never loses it, a real CPU sometimes does.
static int has_store_exclusive(void) {
    for (size_t i = 0; i < code_count; ++i)
        if ((code[i] & 0x3fc00000u) == 0x08000000u) return 1;
    return 0;
}

// One case, compared again when it has a store-exclusive and differs: quietly up to 7 times, then
// once more to report it if every run differed. A translation that loses the monitor every time
// still fails; one that a real CPU loses now and then passes.
static int compare_case_again(const char *name, int mode, int high) {
    if (!has_store_exclusive()) return compare_case(name, mode, high);
    quiet = 1;
    int same = 0;
    for (int attempt = 0; attempt < 8 && !same; ++attempt) same = compare_case(name, mode, high);
    quiet = 0;
    return same || compare_case(name, mode, high);
}

static void differential(const char *name, int mode, int high) {
    unsigned ran[KINDS] = {0}, faulted = 0, failed = 0;
    for (unsigned i = 0; i < CASES; ++i) {
        int kind = (int)rnd(KINDS);
        random_case(kind);
        random_registers(high ? HIGH : LOW);
        ++ran[kind];
        if (!compare_case_again(name, mode, high)) ++failed;
        else if (last_stopped != STOPPED_SVC) ++faulted;
    }
    printf("%s: %u cases (%u faulted or trapped alike), %u failed;", name, CASES, faulted, failed);
    for (int k = 0; k < KINDS; ++k) printf(" %s %u%s", kind_names[k], ran[k], k + 1 < KINDS ? "," : "\n");
    if (failed) ++check_failures;
}

// The 4 GiB mode keeps a guest address beyond 4 GiB in the window: its low 32 bits; the 64-bit one
// goes beyond it, where nothing is mapped.
static void test_beyond_4g(void) {
    code[0] = 0xf9400040u; // ldr x0, [x2]
    code_count = 1;
    case_policy = &enforce_lse;
    random_registers(LOW);
    start.x[2] = (UINT64_C(1) << 32) + LOW + MID;
    memcpy(linear_memory[0], start_memory, REGION);
    Outcome out;
    run(AARCH64_WINDOW_LINEAR_4G, LOW, linear_memory[0], &out);
    uint64_t expected;
    memcpy(&expected, start_memory + MID, 8);
    CHECK_EQ(out.stopped, STOPPED_SVC);
    CHECK_EQ(out.x[0], expected);
    run(AARCH64_WINDOW_LINEAR, LOW, linear_memory[0], &out);
    CHECK_EQ(out.stopped, STOPPED_FAULT);
    CHECK_EQ(out.signal, SIGSEGV);
}

// In a chunked window an address faults where its chunk has no slot: an entry of a page of the
// table that is made (GUEST_WINDOW_NO_CHUNK, a host address that faults), one of a page
// that is not, and the guard past the guest's addresses.
static void test_no_chunk(void) {
    static const uint64_t addresses[] = {
        UINT64_C(0x15000000), UINT64_C(0x7000000000), UINT64_C(0x900000000000), UINT64_C(0x123456789abcd),
    };
    code[0] = 0xf9400040u; // ldr x0, [x2]
    code_count = 1;
    case_policy = &enforce_lse;
    for (size_t i = 0; i < sizeof(addresses) / sizeof(addresses[0]); ++i) {
        random_registers(LOW);
        start.x[2] = addresses[i];
        Outcome out;
        run(AARCH64_WINDOW_CHUNKED, LOW, chunk_memory[0], &out);
        CHECK_EQ(out.stopped, STOPPED_FAULT);
        CHECK_EQ(out.signal, SIGSEGV);
    }
}

// A 32-bit write of WSP, which the window cannot give the host's address, traps, the instructions
// before it done.
static void test_wsp_write(int mode) {
    code[0] = 0xd2800540u; // movz x0, #42
    code[1] = 0x1100101fu; // add wsp, w0, #4
    code_count = 2;
    random_registers(LOW);
    memcpy(window_memory_of(mode)[0], start_memory, REGION);
    Outcome out;
    run(mode, LOW, window_memory_of(mode)[0], &out);
    CHECK_EQ(out.stopped, STOPPED_TRAP);
    CHECK_EQ(out.kind, FN_TRAP_UNSUPPORTED);
    CHECK_EQ(out.pc, CODE + 8);
    CHECK_EQ(out.x[0], 42);
    CHECK_EQ(out.sp, LOW + STACK);
}

// A load-exclusive and its store-exclusive, through x26 and x27, keep the monitor: the store
// succeeds (the differential runs would agree on a failure too).
static void test_exclusive_pair(int mode) {
    code[0] = 0xc85f7c40u; // ldxr x0, [x2]
    code[1] = 0x91000400u; // add x0, x0, #1
    code[2] = 0xc8017c40u; // stxr w1, x0, [x2]
    code_count = 3;
    case_policy = &enforce_lse;
    random_registers(LOW);
    unsigned char *memory = window_memory_of(mode)[0];
    memcpy(memory, start_memory, REGION);
    Outcome out;
    run(mode, LOW, memory, &out);
    uint64_t before, after;
    memcpy(&before, start_memory + (start.x[2] - LOW), 8);
    memcpy(&after, memory + (start.x[2] - LOW), 8);
    CHECK_EQ(out.stopped, STOPPED_SVC);
    CHECK_EQ(out.x[1], 0);
    CHECK_EQ(after, before + 1);
}

int main(void) {
    bank = mmap(NULL, BANK_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (bank == MAP_FAILED || aarch64_build_bank_header(bank, FN_BANK_HEADER_SIZE)) unexpected("bank");
    if (guest_cpu_host(GUEST_AARCH64, &host)) unexpected("host CPU");
    if (guest_cpu_model_init(&lse, GUEST_AARCH64, GUEST_CPU_ARMV8_CRYPTO_LSE, &host, aarch64_isa_translator.emulated))
        unexpected("CPU model");
    guest_isa_policy_init(&enforce_lse, &lse, &host, &aarch64_isa_translator);

    static unsigned char alternate[1 << 16];
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof(alternate)};
    struct sigaction action = {.sa_handler = on_fault, .sa_flags = SA_ONSTACK};
    if (sigaltstack(&stack, NULL) || sigaction(SIGSEGV, &action, NULL) || sigaction(SIGBUS, &action, NULL) ||
        sigaction(SIGILL, &action, NULL))
        unexpected("signal setup");

    for (size_t at = 0; at < REGION; ++at) start_memory[at] = (unsigned char)(at * 7 + at / 4096);
    ordinary_memory[0] = map_at(LOW);
    ordinary_memory[1] = map_at(HIGH);
    linear_memory[0] = map_at(BASE + LOW);
    linear_memory[1] = map_at(BASE + HIGH);
    make_chunked();

    differential("linear", AARCH64_WINDOW_LINEAR, 0);
    differential("linear, above 4 GiB", AARCH64_WINDOW_LINEAR, 1);
    differential("linear 4 GiB", AARCH64_WINDOW_LINEAR_4G, 0);
    differential("chunked", AARCH64_WINDOW_CHUNKED, 0);
    differential("chunked, above 4 GiB", AARCH64_WINDOW_CHUNKED, 1);
    test_beyond_4g();
    test_no_chunk();
    for (int mode = AARCH64_WINDOW_LINEAR; mode <= AARCH64_WINDOW_CHUNKED; ++mode) {
        test_wsp_write(mode);
        test_exclusive_pair(mode);
    }
    return check_result();
}
