#ifndef ELF_RUNTIME_ARCH_AARCH64_SHADOW_EMIT_H
#define ELF_RUNTIME_ARCH_AARCH64_SHADOW_EMIT_H

#include "shadow_abi.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t start_off;
    uint32_t guest_word;
} AArch64LowStubPC;

// Word offsets of the translated instructions. Only one table is allocated for a page.
typedef struct {
    uint16_t *words16;
    uint32_t *words32;
} AArch64OffsetMap;

static inline uint32_t aarch64_offset_bytes(const AArch64OffsetMap *map, size_t guest_word) {
    return (map->words16 ? map->words16[guest_word] : map->words32[guest_word]) * 4u;
}

void aarch64_offset_map_free(AArch64OffsetMap map);

typedef struct AArch64ShadowPage {
    uint64_t guest_page;
    uintptr_t shadow_base;
    AArch64OffsetMap offsets;
    uint64_t generation;
    size_t shadow_bytes;
    size_t main_code_bytes;
    AArch64LowStubPC *stub_pcs;
    size_t stub_pc_count;
    uint32_t *snapshot;
    int immutable;
    struct AArch64ShadowPage *next_in_bank;
    struct AArch64ShadowPage *next_in_bucket;
} AArch64ShadowPage;

_Static_assert(offsetof(AArch64ShadowPage, guest_page) == FN_PAGE_GUEST, "FN_PAGE_GUEST");
_Static_assert(offsetof(AArch64ShadowPage, shadow_base) == FN_PAGE_SHADOW, "FN_PAGE_SHADOW");
_Static_assert(offsetof(AArch64ShadowPage, offsets.words16) == FN_PAGE_OFFSETS16, "FN_PAGE_OFFSETS16");
_Static_assert(offsetof(AArch64ShadowPage, offsets.words32) == FN_PAGE_OFFSETS32, "FN_PAGE_OFFSETS32");
_Static_assert(offsetof(AArch64ShadowPage, generation) == FN_PAGE_GEN, "FN_PAGE_GEN");

typedef struct AArch64ThreadState {
    uint64_t virt_x[4]; // guest x18, x26, x27, x28
    uint64_t tls;
    uint64_t scratch[4];
    uint64_t fixed_bias;
    void *dispatch_sp;
    uint64_t seen_gen;
    uint64_t trap_arg;
    uintptr_t table_base;
    uint64_t saved_x[31];
    uint64_t saved_sp;
    uint64_t saved_nzcv;
    uint64_t saved_fpcr;
    uint64_t saved_fpsr;
    uint64_t pad1;
    _Alignas(16) unsigned char saved_v[32][16];
} AArch64ThreadState;

_Static_assert(offsetof(AArch64ThreadState, virt_x) == FN_VIRT_X18, "FN_VIRT_X18");
_Static_assert(offsetof(AArch64ThreadState, tls) == FN_TLS, "FN_TLS");
_Static_assert(offsetof(AArch64ThreadState, scratch) == FN_SCRATCH0, "FN_SCRATCH0");
_Static_assert(offsetof(AArch64ThreadState, fixed_bias) == FN_FIXED_BIAS, "FN_FIXED_BIAS");
_Static_assert(offsetof(AArch64ThreadState, dispatch_sp) == FN_DISPATCH_SP, "FN_DISPATCH_SP");
_Static_assert(offsetof(AArch64ThreadState, seen_gen) == FN_SEEN_GEN, "FN_SEEN_GEN");
_Static_assert(offsetof(AArch64ThreadState, trap_arg) == FN_TRAP_ARG, "FN_TRAP_ARG");
_Static_assert(offsetof(AArch64ThreadState, table_base) == FN_TABLE_BASE, "FN_TABLE_BASE");
_Static_assert(offsetof(AArch64ThreadState, saved_x) == FN_SAVED_X, "FN_SAVED_X");
_Static_assert(offsetof(AArch64ThreadState, saved_sp) == FN_SAVED_SP, "FN_SAVED_SP");
_Static_assert(offsetof(AArch64ThreadState, saved_nzcv) == FN_SAVED_NZCV, "FN_SAVED_NZCV");
_Static_assert(offsetof(AArch64ThreadState, saved_fpcr) == FN_SAVED_FPCR, "FN_SAVED_FPCR");
_Static_assert(offsetof(AArch64ThreadState, saved_fpsr) == FN_SAVED_FPSR, "FN_SAVED_FPSR");
_Static_assert(offsetof(AArch64ThreadState, saved_v) == FN_SAVED_V, "FN_SAVED_V");

typedef struct {
    const uint32_t *source;      // FN_PAGE_WORDS guest instructions
    uint64_t guest_page;         // aligned guest page base
    uintptr_t bank_base;         // executable bank base (holds trampolines at offset 0)
    uintptr_t shadow_base;       // target address where emitted shadow code will be placed
    uintptr_t fixed_bias;        // host_bias for guest addresses < 4 GiB (when redirect_low_window != 0)
    int redirect_low_window;     // non-zero to redirect < 4 GiB memory accesses via x27 (fixed_bias)
    int immutable;               // non-zero for read-only RX code pages (enables direct cross-page patching)
} AArch64TranslateRequest;

typedef struct {
    uint32_t *code;              // caller frees with free()
    size_t code_bytes;           // exact emitted byte length
    size_t main_code_bytes;      // byte boundary where cold stubs begin
    AArch64OffsetMap offsets; // FN_PAGE_WORDS entries; caller frees with aarch64_offset_map_free()
    AArch64LowStubPC *stub_pcs;  // sorted cold stub guest-word map; caller frees with free()
    size_t stub_pc_count;
} AArch64TranslateResult;

// Assembly entrypoints provided by shadow_entry.S
extern void aarch64_shadow_enter_asm(AArch64ThreadState *state, uintptr_t shadow_pc) __attribute__((noreturn));
extern const unsigned char aarch64_shadow_bank_indirect[], aarch64_shadow_bank_indirect_end[];
extern void aarch64_shadow_dispatch_indirect(void);
extern void aarch64_shadow_direct_trampoline(void);
extern void aarch64_shadow_syscall_trampoline(void);
extern void aarch64_shadow_trap_trampoline(void);

// Host callbacks invoked by shadow_entry.S on cold misses, syscalls, and traps.
uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *state, uint64_t guest_pc);
uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *state, uintptr_t patch_site,
                                        uint64_t guest_pc, uintptr_t dispatch_site);
uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *state, uint64_t next_pc);
void aarch64_shadow_handle_trap(AArch64ThreadState *state, uint64_t guest_pc, uint64_t kind);

uint32_t aarch64_encode_b(int64_t delta_words);
int aarch64_build_bank_header(void *header_buf, size_t header_bytes);
int aarch64_translate_page(const AArch64TranslateRequest *req, AArch64TranslateResult *out);
uint64_t aarch64_shadow_guest_pc(const AArch64ShadowPage *page, uintptr_t host_pc);

#endif
