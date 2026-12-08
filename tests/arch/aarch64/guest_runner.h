#ifndef VMIA_TESTS_AARCH64_GUEST_RUNNER_H
#define VMIA_TESTS_AARCH64_GUEST_RUNNER_H

// Execute a short snippet through the real Shadow translator and register trampolines; built with
// ENGINE_THREADED=1 (run.sh, NAME.threaded), through the threaded tier (arch/aarch64/threaded.h)
// instead: the snippet's unit an array of operations, entered as the engine enters the tier.
#include "arch/aarch64/insn_isa.h"
#include "arch/aarch64/shadow_emit.h"
#ifndef ENGINE_THREADED
#define ENGINE_THREADED 0
#endif
#if ENGINE_THREADED
#include "arch/aarch64/threaded.h"
#endif

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { NOP = 0xd503201fu, SVC = 0xd4000001u, BANK_BYTES = 1 << 20 };

static AArch64ThreadState state;
static _Alignas(16) unsigned char dispatch_stack[1 << 16];
static _Alignas(16) uint64_t guest_stack[1024];
static AArch64ShadowPage *table[FN_TABLE_SIZE];
static _Alignas(FN_CODE_SIZE) uint32_t guest[FN_CODE_WORDS];
static unsigned char *bank;
static size_t bank_used, bank_capacity;
static uintptr_t guest_fixed_bias;
static jmp_buf back;
static uint64_t stop_pc, stop_kind;
enum { STOPPED_SVC = 1, STOPPED_TRAP = 2 };

static void unexpected(const char *what) {
    fprintf(stderr, "aarch64 guest runner: unexpected %s\n", what);
    exit(2);
}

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
    longjmp(back, STOPPED_SVC);
}
uintptr_t aarch64_shadow_handle_trap(AArch64ThreadState *s, uint64_t pc, uint64_t kind) {
    (void)s;
    stop_pc = pc;
    stop_kind = kind;
    longjmp(back, STOPPED_TRAP);
}

#if ENGINE_THREADED
// The operations of the unit run_translated runs (the engine's lookup, for the tier's loop).
static const AArch64ThreadedOp *threaded_ops;
const AArch64ThreadedOp *aarch64_shadow_threaded_lookup(AArch64ThreadState *s, uint64_t pc) {
    (void)s;
    if (pc - (uintptr_t)guest >= sizeof(guest) || (pc & 3)) unexpected("a branch out of the unit");
    return threaded_ops + (pc - (uintptr_t)guest) / 4;
}
#endif

// The guest's registers before each run: x_n = 0x1111 * n, a stack, NZCV = Z C.
static void reset_registers(void) {
    memset(&state, 0, sizeof(state));
    for (int n = 0; n < 31; ++n) state.saved_x[n] = UINT64_C(0x1111) * (uint64_t)n;
    state.virt_x[0] = UINT64_C(0x1111) * 18;
    state.virt_x[1] = UINT64_C(0x1111) * 26;
    state.virt_x[2] = UINT64_C(0x1111) * 27;
    state.virt_x[3] = UINT64_C(0x1111) * 28;
    state.saved_sp = (uint64_t)(uintptr_t)(guest_stack + 512);
    state.saved_nzcv = 0x60000000;
}

static uint64_t reg(int n) {
    switch (n) {
    case 18: return state.virt_x[0];
    case 26: return state.virt_x[1];
    case 27: return state.virt_x[2];
    case 28: return state.virt_x[3];
    default: return state.saved_x[n];
    }
}
static void set_reg(int n, uint64_t value) {
    switch (n) {
    case 18: state.virt_x[0] = value; break;
    case 26: state.virt_x[1] = value; break;
    case 27: state.virt_x[2] = value; break;
    case 28: state.virt_x[3] = value; break;
    default: state.saved_x[n] = value; break;
    }
}

// Runs `code` (then svc #0) translated for `cpu` and `policy`, from the registers in `state`.
static uintptr_t translate(const uint32_t *code, size_t count, const GuestCpuModel *cpu, const GuestIsaPolicy *policy) {
    for (size_t w = 0; w < FN_CODE_WORDS; ++w) guest[w] = NOP;
    memcpy(guest, code, count * sizeof(code[0]));
    guest[count] = SVC;
    uintptr_t shadow = (uintptr_t)bank + bank_used;
    AArch64TranslateRequest request = {
        .source = guest, .guest_page = (uintptr_t)guest, .bank_base = (uintptr_t)bank, .shadow_base = shadow,
        .immutable = 1, .cpu = cpu, .isa = policy,
        .fixed_bias = guest_fixed_bias, .redirect_low_window = guest_fixed_bias != 0,
    };
    AArch64TranslateResult result;
#if ENGINE_THREADED
    if (aarch64_threaded_translate_page(&request, &result)) unexpected("translation failure");
#else
    if (aarch64_translate_page(&request, &result)) unexpected("translation failure");
#endif
#if ENGINE_THREADED
    bank_used = FN_BANK_HEADER_SIZE; // an array is data: the last one is the one run next
#endif
    if (bank_used + result.code_bytes > bank_capacity) unexpected("full bank");
    memcpy((void *)shadow, result.code, result.code_bytes);
    __builtin___clear_cache((char *)shadow, (char *)shadow + result.code_bytes);
    bank_used += (result.code_bytes + 15) & ~(size_t)15;
    uintptr_t entry = shadow + aarch64_offset_bytes(&result.offsets, 0);
    free(result.code);
    aarch64_offset_map_free(result.offsets);
    free(result.stub_pcs);
    return entry;
}

static int run_translated(uintptr_t entry) {
    state.dispatch_sp = dispatch_stack + sizeof(dispatch_stack);
    state.table_base = (uintptr_t)table;
    state.fixed_bias = guest_fixed_bias;
    int stopped = setjmp(back);
#if ENGINE_THREADED
    // As the engine sends a thread into the tier: its entry, the guest pc in the state.
    threaded_ops = (const AArch64ThreadedOp *)entry;
    state.threaded.pc = (uintptr_t)guest;
    if (!stopped) aarch64_shadow_enter_asm(&state, (uintptr_t)aarch64_threaded_entry);
#else
    if (!stopped) aarch64_shadow_enter_asm(&state, entry);
#endif
    return stopped;
}

static void init_bank(size_t capacity) {
    bank_capacity = capacity;
    bank = mmap(NULL, capacity, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (bank == MAP_FAILED || aarch64_build_bank_header(bank, FN_BANK_HEADER_SIZE)) unexpected("bank");
    bank_used = FN_BANK_HEADER_SIZE;
}

#endif
