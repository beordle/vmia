// Runs the generated branch stubs and bank header on an AArch64 CPU. A warm direct edge that
// cannot be chained must use the published translation without calling the locking resolver.
#include "arch/aarch64/shadow_emit.h"
#include "check.h"

#include <setjmp.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { GUEST_SOURCE = 2 * FN_PAGE_SIZE, GUEST_TARGET = GUEST_SOURCE + FN_PAGE_SIZE,
       FAR_DISTANCE = 1 << 27, TARGET_SLOT = GUEST_TARGET / FN_CODE_SIZE };

static AArch64ThreadState state;
static _Alignas(16) unsigned char guest_stack[4096], dispatch_stack[16384];
static _Atomic(AArch64ShadowPage *) table[FN_TABLE_SIZE];
static AArch64ShadowPage *target;
static uintptr_t patch_site;
static jmp_buf back;
static unsigned direct_calls;

static void unexpected(const char *what) {
    fprintf(stderr, "guest_branch_dispatch: unexpected %s\n", what);
    exit(2);
}

uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *s, uint64_t pc) {
    (void)s, (void)pc;
    unexpected("slow indirect branch");
    return 0;
}

uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *s, uintptr_t site, uint64_t pc) {
    CHECK(s == &state);
    CHECK_EQ(site, patch_site);
    CHECK_EQ(pc, GUEST_TARGET + 4);
    ++direct_calls;
    atomic_store_explicit(&table[TARGET_SLOT], target, memory_order_release);
    s->seen_gen = target->generation;
    return target->shadow_base + aarch64_offset_bytes(&target->offsets, 1);
}

uintptr_t aarch64_shadow_resolve_learn(AArch64ThreadState *s, uintptr_t site, uint64_t pc) {
    (void)s, (void)site, (void)pc;
    unexpected("indirect branch");
    return 0;
}
uintptr_t aarch64_shadow_handle_trap(AArch64ThreadState *s, uint64_t pc, uint64_t kind) {
    (void)s, (void)pc, (void)kind;
    unexpected("trap");
    return 0;
}

uintptr_t aarch64_shadow_handle_async_signal(AArch64ThreadState *s, uint64_t pc) {
    (void)s, (void)pc;
    unexpected("async signal");
    return 0;
}

uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *s, uint64_t next_pc) {
    CHECK(s == &state);
    CHECK_EQ(next_pc, GUEST_TARGET + 12);
    longjmp(back, 1);
}

// The page keeps its compact offset map in itself (aarch64_page_take_offsets), so it is filled in place.
static void translate(AArch64ShadowPage *page, uintptr_t bank, uintptr_t shadow, uint64_t guest_pc, int immutable,
                      uint64_t generation, const uint32_t *instructions, size_t count) {
    uint32_t guest[FN_CODE_WORDS];
    for (size_t i = 0; i < FN_CODE_WORDS; ++i) guest[i] = 0xd503201fu; // nop
    memcpy(guest, instructions, count * sizeof(*instructions));
    AArch64TranslateRequest request = {.source = guest, .guest_page = guest_pc, .bank_base = bank,
                                       .shadow_base = shadow, .immutable = immutable};
    AArch64TranslateResult result;
    if (aarch64_translate_page(&request, &result) || result.code_bytes > 2 * FN_PAGE_SIZE)
        unexpected("translation");
    memcpy((void *)shadow, result.code, result.code_bytes);
    __builtin___clear_cache((char *)shadow, (char *)shadow + result.code_bytes);
    free(result.code);
    free(result.stub_pcs);
    *page = (AArch64ShadowPage){.guest_page = guest_pc, .shadow_base = shadow, .immutable = immutable};
    aarch64_page_take_offsets(page, result.offsets, generation);
}

static void run(uint64_t result, unsigned expected_calls) {
    state.saved_x[15] = 0x1515;
    state.saved_x[16] = 0x1616;
    state.saved_x[17] = 0x1717;
    state.saved_nzcv = 0xa0000000;
    if (!setjmp(back)) aarch64_shadow_enter_asm(&state, patch_site);
    CHECK_EQ(direct_calls, expected_calls);
    CHECK_EQ(state.saved_x[0], result);
    CHECK_EQ(state.saved_x[15], 0x1515);
    CHECK_EQ(state.saved_x[16], 0x1616);
    CHECK_EQ(state.saved_x[17], 0x1717);
    CHECK_EQ(state.saved_nzcv, 0xa0000000);
    CHECK_EQ(state.seen_gen, target->generation);
}

int main(void) {
    size_t bank_bytes = 5 * FN_PAGE_SIZE;
    size_t reserved = FAR_DISTANCE + bank_bytes;
    unsigned char *mapping = mmap(NULL, reserved, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) unexpected("bank reservation");
    unsigned char *far_bank = mapping + FAR_DISTANCE;
    int prot = PROT_READ | PROT_WRITE | PROT_EXEC;
    if (mprotect(mapping, bank_bytes, prot) || mprotect(far_bank, bank_bytes, prot) ||
        aarch64_build_bank_header(mapping, FN_BANK_HEADER_SIZE) ||
        aarch64_build_bank_header(far_bank, FN_BANK_HEADER_SIZE)) unexpected("bank setup");
    __builtin___clear_cache((char *)mapping, (char *)mapping + FN_BANK_HEADER_SIZE);
    __builtin___clear_cache((char *)far_bank, (char *)far_bank + FN_BANK_HEADER_SIZE);

    uintptr_t bank = (uintptr_t)mapping;
    uintptr_t far = (uintptr_t)far_bank;
    uint32_t branch[] = {aarch64_encode_b((GUEST_TARGET + 4 - GUEST_SOURCE) / 4)};
    uint32_t return_42[] = {0xd4200000u, 0xd2800540u, 0xd4000001u}; // brk; mov x0, #42; svc
    uint32_t return_43[] = {0xd4200000u, 0xd2800560u, 0xd4000001u}; // brk; mov x0, #43; svc
    static AArch64ShadowPage source, near, distant;
    translate(&source, bank, bank + FN_PAGE_SIZE, GUEST_SOURCE, 1, 1, branch, 1);
    translate(&near, bank, bank + 3 * FN_PAGE_SIZE, GUEST_TARGET, 0, 2, return_42, 3);
    translate(&distant, far, far + 3 * FN_PAGE_SIZE, GUEST_TARGET, 1, 3, return_43, 3);
    // Exercise the 32-bit offset layout in the far case as well as the common compact layout.
    uint32_t *wide = calloc(FN_CODE_WORDS, sizeof(*wide));
    if (!wide) unexpected("allocation");
    wide[1] = aarch64_offset_bytes(&distant.offsets, 1) / 4;
    aarch64_page_free_offsets(&distant);
    aarch64_page_take_offsets(&distant, (AArch64OffsetMap){.words32 = wide}, 3);
    CHECK_EQ(distant.lookup_gen, FN_LOOKUP_GEN_NEVER);
    CHECK_EQ(source.lookup_gen, 1);

    patch_site = source.shadow_base + aarch64_offset_bytes(&source.offsets, 0);
    state.saved_sp = (uintptr_t)(guest_stack + sizeof(guest_stack));
    state.dispatch_sp = dispatch_stack + sizeof(dispatch_stack);
    state.table_base = (uintptr_t)table;
    target = &near;
    run(42, 1); // unpublished target
    run(42, 1); // warm mutable target

    atomic_store_explicit(&table[TARGET_SLOT], NULL, memory_order_release);
    target = &distant;
    run(43, 2); // invalidated target, now translated in a different bank
    run(43, 2); // warm immutable target outside branch range

    atomic_store_explicit(&table[TARGET_SLOT], &source, memory_order_release);
    run(43, 3); // occupied slot for a different guest page

    near.immutable = 1; // no guest is running while the test changes the published metadata
    target = &near;
    atomic_store_explicit(&table[TARGET_SLOT], target, memory_order_release);
    state.seen_gen = 1;
    run(42, 4); // warm immutable target close enough for the resolver to chain

    aarch64_page_free_offsets(&source);
    aarch64_page_free_offsets(&near);
    aarch64_page_free_offsets(&distant);
    munmap(mapping, reserved);
    return check_result();
}
