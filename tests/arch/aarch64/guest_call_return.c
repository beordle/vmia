// Guest calls, returns and indirect branches through translated code on an AArch64 CPU (run.sh runs
// it under qemu-aarch64 with several -cpu models): the guest programs below (assembly, run where
// they are, as a guest's code) are translated on demand by a small engine of the test's own, in
// one of three ways (immutable pages, which chain their direct branches; pages the guest can write;
// pages without a compact offset map, whose lookups go on in the bank header), and run through
// the real trampolines until they reach guest_exit. Checked, besides each program's result: a
// callee sees the guest's return address in x30, after BL and after BLR x30; returns that do not
// go back to their call (a callee that returns elsewhere, through another register, or a longjmp
// that drops a deep chain of frames); recursion deeper than any return stack; the engine dropping
// every translation in the middle of a call chain, its code overwritten with UDF so that a stale
// host return address would fault, which the return stack must not hold then; returns that the
// return stack alone takes, with nothing in the table; BLR, BR and RET through ordinary, borrowed (x16, x17) and
// virtual (x18, x26) registers to hundreds of targets; and, once warm, that none of it calls the
// engine. The guest's x15..x17, NZCV, sp and x30 are as the program left them (x30: guest_exit,
// where its last return went). Also checked: inline target sites (a BR or BLR of one target linked
// to it, of many skipped, linked again after its target's translation went); conditional branches
// within the page and out of it; and the benchmark's workloads (tests/perf/calls.c), compiled code,
// whose results must be the native ones, and whose ways to their targets the counting build counts.

#include "arch/aarch64/shadow_emit.h"
#include "check.h"

#include <setjmp.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

// The workloads of the benchmark (tests/perf/calls.c), run below as compiled guest code.
#undef _GNU_SOURCE
#define main calls_main
#define run calls_run
#include "../../perf/calls.c"
#undef run
#undef main

// ---- The guest programs -----------------------------------------------------------------------
//
// Each starts a region of its own (FN_CODE_SIZE), so that calls between them leave the page.

__asm__(
    ".pushsection .text\n"
    ".p2align 10\n"
    ".globl guest_exit\n"
    "guest_exit:\n"
    "    mov x8, #93\n"
    "    svc #0\n"

    // sum(n) = n + sum_far(n - 1), sum_far the same in another region.
    ".p2align 10\n"
    ".globl guest_sum\n"
    "guest_sum:\n"
    "    cbz x0, 1f\n"
    "    stp x29, x30, [sp, #-32]!\n"
    "    str x0, [sp, #16]\n"
    "    sub x0, x0, #1\n"
    "    bl guest_sum_far\n"
    "    ldr x1, [sp, #16]\n"
    "    add x0, x0, x1\n"
    "    ldp x29, x30, [sp], #32\n"
    "1:  ret\n"

    // The return address a callee sees.
    ".globl guest_get_lr, guest_lr_bl, guest_lr_bl_site, guest_lr_blr, guest_lr_blr_site\n"
    "guest_get_lr:\n"
    "    mov x0, x30\n"
    "    ret\n"
    "guest_lr_bl:\n"
    "    stp x29, x30, [sp, #-16]!\n"
    "    bl guest_get_lr\n"
    "guest_lr_bl_site:\n"
    "    ldp x29, x30, [sp], #16\n"
    "    ret\n"
    "guest_lr_blr:\n"
    "    stp x29, x30, [sp, #-16]!\n"
    "    adr x30, guest_get_lr\n"
    "    blr x30\n"
    "guest_lr_blr_site:\n"
    "    ldp x29, x30, [sp], #16\n"
    "    ret\n"

    // Returns that do not go back to their call: x0 + 3.
    ".globl guest_mismatch\n"
    "guest_mismatch:\n"
    "    stp x29, x30, [sp, #-16]!\n"
    "    bl 2f\n"              // returns to 3f
    "    add x0, x0, #1000\n"
    "3:  add x0, x0, #1\n"
    "    adr x1, 4f\n"
    "    bl 5f\n"              // returns through x1, to 4f
    "    add x0, x0, #1000\n"
    "4:  add x0, x0, #2\n"
    "    ldp x29, x30, [sp], #16\n"
    "    mov x26, x30\n"
    "    ret x26\n"
    "2:  adr x30, 3b\n"
    "    ret\n"
    "5:  ret x1\n"

    ".p2align 10\n"
    ".globl guest_sum_far\n"
    "guest_sum_far:\n"
    "    cbz x0, 1f\n"
    "    stp x29, x30, [sp, #-32]!\n"
    "    str x0, [sp, #16]\n"
    "    sub x0, x0, #1\n"
    "    bl guest_sum\n"
    "    ldr x1, [sp, #16]\n"
    "    add x0, x0, x1\n"
    "    ldp x29, x30, [sp], #32\n"
    "1:  ret\n"

    // sum(n), the engine asked to drop every translation (svc 1000) at the deepest call.
    ".globl guest_sum_invalidate\n"
    "guest_sum_invalidate:\n"
    "    cbnz x0, 1f\n"
    "    mov x8, #1000\n"
    "    svc #0\n"
    "    ret\n"
    "1:  stp x29, x30, [sp, #-32]!\n"
    "    str x0, [sp, #16]\n"
    "    sub x0, x0, #1\n"
    "    bl guest_sum_invalidate\n"
    "    ldr x1, [sp, #16]\n"
    "    add x0, x0, x1\n"
    "    ldp x29, x30, [sp], #32\n"
    "    ret\n"

    // setjmp, 50 calls deep, longjmp(7) back over them, then sum(10): 7 + 100 + 55.
    ".p2align 10\n"
    ".globl guest_longjmp\n"
    "guest_longjmp:\n"
    "    stp x29, x30, [sp, #-16]!\n"
    "    adrp x1, guest_jmpbuf\n"
    "    add x1, x1, :lo12:guest_jmpbuf\n"
    "    bl guest_setjmp\n"
    "    cbnz x0, 1f\n"
    "    mov x0, #50\n"
    "    bl guest_dive\n"
    "    brk #1\n"
    "1:  add x2, x0, #100\n"
    "    mov x0, #10\n"
    "    bl guest_sum\n"
    "    add x0, x0, x2\n"
    "    ldp x29, x30, [sp], #16\n"
    "    ret\n"
    "guest_setjmp:\n"
    "    mov x2, sp\n"
    "    stp x2, x30, [x1]\n"
    "    str x29, [x1, #16]\n"
    "    mov x0, #0\n"
    "    ret\n"
    "guest_dive:\n"
    "    cbz x0, 2f\n"
    "    stp x29, x30, [sp, #-16]!\n"
    "    sub x0, x0, #1\n"
    "    bl guest_dive\n"
    "    brk #2\n"
    "2:  ldp x2, x30, [x1]\n"
    "    ldr x29, [x1, #16]\n"
    "    mov sp, x2\n"
    "    mov x0, #7\n"
    "    ret\n"

    // 256 functions, 16 bytes apart, over four regions: target i adds i + 1 to x0.
    ".p2align 10\n"
    ".globl guest_targets\n"
    "guest_targets:\n"
    ".set target_index, 0\n"
    ".rept 256\n"
    "    add x0, x0, #(target_index + 1)\n"
    "    ret\n"
    "    nop\n"
    "    nop\n"
    ".set target_index, target_index + 1\n"
    ".endr\n"

    // n calls through REG to target (7k mod 256) for k < n; the sum of what they add.
    ".macro indirect_caller reg\n"
    ".p2align 10\n"
    ".globl guest_indirect_\\reg\n"
    "guest_indirect_\\reg:\n"
    "    stp x29, x30, [sp, #-48]!\n"
    "    stp x19, x20, [sp, #16]\n"
    "    str x21, [sp, #32]\n"
    "    mov x19, x0\n"
    "    mov x20, #0\n"
    "    mov x21, #0\n"
    "1:  cbz x19, 2f\n"
    "    mov x11, #7\n"
    "    mul x10, x21, x11\n"
    "    and x10, x10, #255\n"
    "    adrp x9, guest_targets\n"
    "    add x9, x9, :lo12:guest_targets\n"
    "    add \\reg, x9, x10, lsl #4\n"
    "    mov x0, x20\n"
    "    blr \\reg\n"
    "    mov x20, x0\n"
    "    add x21, x21, #1\n"
    "    sub x19, x19, #1\n"
    "    b 1b\n"
    "2:  mov x0, x20\n"
    "    ldr x21, [sp, #32]\n"
    "    ldp x19, x20, [sp, #16]\n"
    "    ldp x29, x30, [sp], #48\n"
    "    ret\n"
    ".endm\n"
    "indirect_caller x9\n"
    "indirect_caller x16\n"
    "indirect_caller x17\n"
    "indirect_caller x18\n"
    "indirect_caller x26\n"
    "indirect_caller x30\n"

    // A jump table of 64 cases through REG, case (5k mod 64) for k < n; case i adds i + 1.
    ".macro switch_caller reg\n"
    ".p2align 10\n"
    ".globl guest_switch_\\reg\n"
    "guest_switch_\\reg:\n"
    "    mov x9, x0\n"
    "    mov x12, #0\n"
    "    mov x13, #0\n"
    "    mov x7, x30\n"
    "1:  cbz x9, 2f\n"
    "    mov x11, #5\n"
    "    mul x10, x13, x11\n"
    "    and x10, x10, #63\n"
    "    adr x14, 3f\n"
    "    add \\reg, x14, x10, lsl #3\n"
    "    br \\reg\n"
    "4:  add x13, x13, #1\n"
    "    sub x9, x9, #1\n"
    "    b 1b\n"
    "2:  mov x0, x12\n"
    "    ret x7\n"
    "3:\n"
    ".set case_index, 0\n"
    ".rept 64\n"
    "    add x12, x12, #(case_index + 1)\n"
    "    b 4b\n"
    ".set case_index, case_index + 1\n"
    ".endr\n"
    ".endm\n"
    "switch_caller x16\n"
    "switch_caller x17\n"
    "switch_caller x26\n"
    "switch_caller x30\n"

    // n calls through x9, and n jumps through x17 that return through x30, all to target 3 (adds 4):
    // inline target sites of one target.
    ".p2align 10\n"
    ".globl guest_mono_blr, guest_mono_br\n"
    "guest_mono_blr:\n"
    "    stp x29, x30, [sp, #-32]!\n"
    "    stp x19, x20, [sp, #16]\n"
    "    mov x19, x0\n"
    "    mov x20, #0\n"
    "    adrp x9, guest_targets\n"
    "    add x9, x9, :lo12:guest_targets\n"
    "    add x9, x9, #48\n"
    "1:  cbz x19, 2f\n"
    "    mov x0, x20\n"
    "    blr x9\n"
    "    mov x20, x0\n"
    "    sub x19, x19, #1\n"
    "    b 1b\n"
    "2:  mov x0, x20\n"
    "    ldp x19, x20, [sp, #16]\n"
    "    ldp x29, x30, [sp], #32\n"
    "    ret\n"
    "guest_mono_br:\n"
    "    stp x29, x30, [sp, #-32]!\n"
    "    stp x19, x20, [sp, #16]\n"
    "    mov x19, x0\n"
    "    mov x20, #0\n"
    "1:  cbz x19, 2f\n"
    "    mov x0, x20\n"
    "    adrp x17, guest_targets\n"
    "    add x17, x17, :lo12:guest_targets\n"
    "    add x17, x17, #48\n"
    "    adr x30, 3f\n"
    "    br x17\n"
    "3:  mov x20, x0\n"
    "    sub x19, x19, #1\n"
    "    b 1b\n"
    "2:  mov x0, x20\n"
    "    ldp x19, x20, [sp, #16]\n"
    "    ldp x29, x30, [sp], #32\n"
    "    ret\n"

    // Conditional branches within the page and out of it (branches_sum): for i from n - 1 down to 0,
    // in the virtual x26, odd i add 1 (TBZ within), i with bit 1 set 10 (TBNZ out), i & 12 == 4 100
    // (B.EQ out), i & 16 == 0 1000 (CBZ out), each way out coming back with a B; CBNZ back.
    ".p2align 10\n"
    ".globl guest_branches\n"
    "guest_branches:\n"
    "    mov x1, #0\n"
    "    mov x26, x0\n"
    "1:  sub x26, x26, #1\n"
    "    tbz x26, #0, 2f\n"
    "    add x1, x1, #1\n"
    "2:  tbnz x26, #1, guest_branches_far_a\n"
    "guest_branches_3:\n"
    "    and x2, x26, #12\n"
    "    cmp x2, #4\n"
    "    b.eq guest_branches_far_b\n"
    "guest_branches_4:\n"
    "    and x3, x26, #16\n"
    "    cbz x3, guest_branches_far_c\n"
    "guest_branches_5:\n"
    "    cbnz x26, 1b\n"
    "    mov x0, x1\n"
    "    cmp xzr, xzr\n" // NZCV as the run began: Z and C
    "    ret\n"
    ".p2align 10\n"
    "guest_branches_far_a:\n"
    "    add x1, x1, #10\n"
    "    b guest_branches_3\n"
    "guest_branches_far_b:\n"
    "    add x1, x1, #100\n"
    "    b guest_branches_4\n"
    "guest_branches_far_c:\n"
    "    add x1, x1, #1000\n"
    "    b guest_branches_5\n"
    ".popsection\n"
    ".pushsection .bss\n"
    ".p2align 4\n"
    "guest_jmpbuf:\n"
    "    .zero 32\n"
    ".popsection\n");

extern const uint32_t guest_targets[], guest_exit[], guest_sum[], guest_lr_bl[], guest_lr_bl_site[], guest_lr_blr[],
    guest_lr_blr_site[], guest_mismatch[], guest_sum_invalidate[], guest_longjmp[], guest_indirect_x9[],
    guest_indirect_x16[], guest_indirect_x17[], guest_indirect_x18[], guest_indirect_x26[],
    guest_indirect_x30[], guest_switch_x16[], guest_switch_x17[], guest_switch_x26[], guest_switch_x30[],
    guest_mono_blr[], guest_mono_br[], guest_branches[];

// ---- The engine -------------------------------------------------------------------------------

enum { BANK_BYTES = 32 << 20, MAX_PAGES = 256, GUEST_STACK = 1 << 20, SYS_EXIT = 93, SYS_DROP = 1000 };
enum { MODE_IMMUTABLE, MODE_MUTABLE, MODE_WIDE, MODE_COUNT };
static const char *const mode_names[MODE_COUNT] = {"immutable", "mutable", "wide offsets"};

static AArch64ThreadState state;
static _Alignas(16) unsigned char dispatch_stack[1 << 16];
static unsigned char *guest_stack;
static _Atomic(AArch64ShadowPage *) table[FN_TABLE_SIZE];
static AArch64ShadowPage pages[MAX_PAGES];
static size_t page_count;
static unsigned char *bank;
static size_t bank_used;
static uint64_t generation;
static int mode;
static jmp_buf back;
static unsigned engine_calls, drops;
// What the engine did with inline target sites (aarch64_inline_site_learn), and the branches it
// linked, each with what it held before (drop_region puts it back).
static unsigned learned, missed, skipped;
static struct {
    uint32_t *site;
    uint32_t orig;
    uint64_t region;
} links[1024];
static size_t link_count;

static void unexpected(const char *what) {
    fprintf(stderr, "guest_call_return: unexpected %s\n", what);
    exit(2);
}

static AArch64ShadowPage *page_for(uint64_t pc) {
    uint64_t region = pc & ~(uint64_t)(FN_CODE_SIZE - 1);
    for (size_t i = 0; i < page_count; ++i)
        if (pages[i].guest_page == region) {
            atomic_store_explicit(&table[(region >> FN_CODE_SHIFT) & (FN_TABLE_SIZE - 1)], &pages[i], memory_order_release);
            return &pages[i];
        }
    if (page_count == MAX_PAGES) unexpected("number of pages");
    AArch64TranslateRequest request = {.source = (const uint32_t *)(uintptr_t)region, .guest_page = region,
                                       .bank_base = (uintptr_t)bank, .shadow_base = (uintptr_t)bank + bank_used,
                                       .immutable = mode != MODE_MUTABLE};
    AArch64TranslateResult result;
    if (aarch64_translate_page(&request, &result) || bank_used + result.code_bytes > BANK_BYTES)
        unexpected("translation");
    memcpy(bank + bank_used, result.code, result.code_bytes);
    __builtin___clear_cache((char *)bank + bank_used, (char *)bank + bank_used + result.code_bytes);
    free(result.code);
    free(result.stub_pcs);
    if (mode == MODE_WIDE && result.offsets.compact) {
        uint16_t *words = malloc(FN_CODE_WORDS * sizeof(*words));
        if (!words) unexpected("allocation");
        for (size_t w = 0; w < FN_CODE_WORDS; ++w) words[w] = (uint16_t)(aarch64_offset_bytes(&result.offsets, w) / 4);
        aarch64_offset_map_free(result.offsets);
        result.offsets = (AArch64OffsetMap){.words16 = words};
    }
    AArch64ShadowPage *page = &pages[page_count++];
    *page = (AArch64ShadowPage){.guest_page = region, .shadow_base = (uintptr_t)bank + bank_used,
                                .shadow_bytes = result.code_bytes, .main_code_bytes = result.main_code_bytes,
                                .immutable = request.immutable};
    aarch64_page_take_offsets(page, result.offsets, ++generation);
    CHECK_EQ(page->lookup_gen, mode == MODE_WIDE ? FN_LOOKUP_GEN_NEVER : generation);
    bank_used += (result.code_bytes + 15) & ~(size_t)15;
    atomic_store_explicit(&table[(region >> FN_CODE_SHIFT) & (FN_TABLE_SIZE - 1)], page, memory_order_release);
    return page;
}

// Where translated code goes on at guest pc `pc`, its page published. The test's code is in place
// (__builtin___clear_cache) before it is published, so the thread has seen every generation.
static uintptr_t shadow_pc(uint64_t pc) {
    AArch64ShadowPage *page = page_for(pc);
    state.seen_gen = generation;
    return page->shadow_base + aarch64_offset_bytes(&page->offsets, (pc & (FN_CODE_SIZE - 1)) / 4);
}

static void unpublish_all(void) {
    for (size_t i = 0; i < FN_TABLE_SIZE; ++i) atomic_store_explicit(&table[i], NULL, memory_order_relaxed);
}

// Drops every translation, as the engine does when the guest writes its code: unpublished, freed,
// its code overwritten with UDF, so that a jump to it faults, and the return stack emptied
// (engine/shadow/aarch64.c, drop_return_stacks).
static void drop_all(void) {
    unpublish_all();
    aarch64_return_stack_clear(&state);
    for (size_t i = 0; i < page_count; ++i) {
        memset((void *)pages[i].shadow_base, 0, pages[i].shadow_bytes);
        __builtin___clear_cache((char *)pages[i].shadow_base, (char *)pages[i].shadow_base + pages[i].shadow_bytes);
        aarch64_page_free_offsets(&pages[i]);
    }
    page_count = 0;
    link_count = 0;
    ++drops;
}

// Drops the translation of one region, as the engine does when the guest writes it: unpublished,
// its code overwritten with UDF, the branches linked to it put back (engine/shadow/aarch64.c,
// invalidate_code_locked).
static void drop_region(uint64_t region) {
    for (size_t i = 0; i < link_count; ++i)
        if (links[i].region == region) {
            __atomic_store_n(links[i].site, links[i].orig, __ATOMIC_RELEASE);
            __builtin___clear_cache((char *)links[i].site, (char *)(links[i].site + 1));
            links[i--] = links[--link_count];
        }
    for (size_t i = 0; i < page_count; ++i) {
        if (pages[i].guest_page != region) continue;
        atomic_store_explicit(&table[(region >> FN_CODE_SHIFT) & (FN_TABLE_SIZE - 1)], NULL, memory_order_relaxed);
        memset((void *)pages[i].shadow_base, 0, pages[i].shadow_bytes);
        __builtin___clear_cache((char *)pages[i].shadow_base, (char *)pages[i].shadow_base + pages[i].shadow_bytes);
        pages[i].guest_page = 1; // no region
    }
    aarch64_return_stack_clear(&state);
    ++drops;
}

static void patch_word(uint32_t *word, uint32_t value) {
    __atomic_store_n(word, value, __ATOMIC_RELEASE);
    __builtin___clear_cache((char *)word, (char *)(word + 1));
}

// Whether the B at `site` can be linked to `shadow`, the translation of `pc`.
static int can_link(uintptr_t site, uintptr_t shadow, uint64_t pc) {
    int64_t delta = (int64_t)shadow - (int64_t)site;
    return page_for(pc)->immutable && delta >= -(1LL << 27) && delta < (1LL << 27);
}

static void link(uintptr_t site, uintptr_t shadow, uint64_t pc) {
    if (link_count == sizeof(links) / sizeof(links[0])) unexpected("number of links");
    links[link_count++] = (__typeof__(links[0])){
        .site = (uint32_t *)site, .orig = *(uint32_t *)site, .region = pc & ~(uint64_t)(FN_CODE_SIZE - 1)};
    patch_word((uint32_t *)site, aarch64_encode_b(((int64_t)shadow - (int64_t)site) / 4));
}

uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *s, uint64_t pc) {
    CHECK(s == &state);
    ++engine_calls;
    return shadow_pc(pc);
}

// Chains the branch at `site` to an immutable target in reach, as the engine does.
uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *s, uintptr_t site, uint64_t pc) {
    CHECK(s == &state);
    ++engine_calls;
    uintptr_t shadow = shadow_pc(pc);
    if (can_link(site, shadow, pc)) link(site, shadow, pc);
    return shadow;
}

// Learns or counts an inline target site's target, as the engine does.
uintptr_t aarch64_shadow_resolve_learn(AArch64ThreadState *s, uintptr_t site, uint64_t pc) {
    CHECK(s == &state);
    CHECK(mode != MODE_MUTABLE);
    ++engine_calls;
    uintptr_t shadow = shadow_pc(pc);
    AArch64InlineSite words;
    if (!aarch64_inline_site(site, &words)) return shadow; // skipped while the thread was past it
    switch (aarch64_inline_site_learn(&words, pc, can_link((uintptr_t)words.link, shadow, pc), patch_word)) {
    case AARCH64_SITE_LEARNED:
        ++learned;
        link((uintptr_t)words.link, shadow, pc);
        break;
    case AARCH64_SITE_MISSED: ++missed; break;
    case AARCH64_SITE_SKIPPED: ++skipped; break;
    case AARCH64_SITE_KEPT: break;
    }
    return shadow;
}

uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *s, uint64_t next_pc) {
    CHECK(s == &state);
    if (s->saved_x[8] == SYS_EXIT) longjmp(back, 1);
    if (s->saved_x[8] != SYS_DROP) unexpected("system call");
    drop_all();
    return shadow_pc(next_pc);
}

uintptr_t aarch64_shadow_handle_trap(AArch64ThreadState *s, uint64_t pc, uint64_t kind) {
    (void)s;
    fprintf(stderr, "guest_call_return: trap %llu at %#llx\n", (unsigned long long)kind, (unsigned long long)pc);
    exit(2);
}

uintptr_t aarch64_shadow_handle_async_signal(AArch64ThreadState *s, uint64_t pc) {
    (void)s, (void)pc;
    unexpected("async signal");
    return 0;
}

// ---- Running them -----------------------------------------------------------------------------

// COMPILED: code a compiler made, which may leave the flags as it likes.
enum { KEEP_X15 = 1, KEEP_X16 = 2, KEEP_X17 = 4, KEEP_X30 = 8, KEEP_ALL = 15, COMPILED = 16 };

// Runs `entry` with x0 = arg, returning to guest_exit; returns its x0. The registers in `keep` must
// come back as they went in.
static uint64_t run(const uint32_t *entry, uint64_t arg, unsigned keep) {
    uintptr_t top = (uintptr_t)guest_stack + GUEST_STACK;
    memset(state.saved_x, 0, sizeof(state.saved_x));
    state.saved_x[0] = arg;
    state.saved_x[15] = 0x1515;
    state.saved_x[16] = 0x1616;
    state.saved_x[17] = 0x1717;
    state.saved_x[30] = (uintptr_t)guest_exit;
    state.saved_sp = top;
    state.saved_nzcv = 0x60000000;
    if (!setjmp(back)) aarch64_shadow_enter_asm(&state, shadow_pc((uintptr_t)entry));
    CHECK_EQ(state.saved_sp, top);
    if (!(keep & COMPILED)) CHECK_EQ(state.saved_nzcv, 0x60000000);
    if (keep & KEEP_X30) CHECK_EQ(state.saved_x[30], (uintptr_t)guest_exit);
    if (keep & KEEP_X15) CHECK_EQ(state.saved_x[15], 0x1515);
    if (keep & KEEP_X16) CHECK_EQ(state.saved_x[16], 0x1616);
    if (keep & KEEP_X17) CHECK_EQ(state.saved_x[17], 0x1717);
    return state.saved_x[0];
}

static uint64_t indirect_sum(uint64_t n) {
    uint64_t sum = 0;
    for (uint64_t k = 0; k < n; ++k) sum += ((7 * k) & 255) + 1;
    return sum;
}

static uint64_t switch_sum(uint64_t n) {
    uint64_t sum = 0;
    for (uint64_t k = 0; k < n; ++k) sum += ((5 * k) & 63) + 1;
    return sum;
}

static const struct {
    const char *name;
    const uint32_t *entry;
    uint64_t arg, result;
    unsigned keep;
} programs[] = {
    {"sum", guest_sum, 10, 55, KEEP_ALL},
    {"deep sum", guest_sum, 3000, 3000 * 3001 / 2, KEEP_ALL},
    {"mismatched returns", guest_mismatch, 39, 42, KEEP_ALL},
    {"longjmp", guest_longjmp, 0, 162, KEEP_ALL},
    {"blr x9", guest_indirect_x9, 1000, 0, KEEP_ALL},
    {"blr x16", guest_indirect_x16, 1000, 0, KEEP_X15 | KEEP_X17},
    {"blr x17", guest_indirect_x17, 1000, 0, KEEP_X15 | KEEP_X16},
    {"blr x18", guest_indirect_x18, 1000, 0, KEEP_ALL},
    {"blr x26", guest_indirect_x26, 1000, 0, KEEP_ALL},
    {"blr x30", guest_indirect_x30, 1000, 0, KEEP_ALL},
    {"br x16", guest_switch_x16, 500, 1, KEEP_X15 | KEEP_X17},
    {"br x17", guest_switch_x17, 500, 1, KEEP_X15 | KEEP_X16},
    {"br x26", guest_switch_x26, 500, 1, KEEP_ALL},
    {"br x30", guest_switch_x30, 500, 1, KEEP_X15 | KEEP_X16 | KEEP_X17},
    {"blr x9, one target", guest_mono_blr, 1000, 4000, KEEP_ALL},
    {"br x17, one target", guest_mono_br, 1000, 4000, KEEP_X15 | KEEP_X16},
    {"conditional branches", guest_branches, 100, 0, KEEP_ALL},
};

static uint64_t branches_sum(uint64_t n) {
    uint64_t sum = 0;
    for (uint64_t i = 0; i < n; ++i)
        sum += (i & 1 ? 1 : 0) + (i & 2 ? 10 : 0) + ((i & 12) == 4 ? 100 : 0) + (i & 16 ? 0 : 1000);
    return sum;
}

static uint64_t expected(size_t i) {
    if (programs[i].entry == guest_branches) return branches_sum(programs[i].arg);
    if (programs[i].entry == guest_sum || programs[i].entry == guest_mismatch || programs[i].entry == guest_longjmp ||
        programs[i].entry == guest_mono_blr || programs[i].entry == guest_mono_br)
        return programs[i].result;
    return programs[i].result ? switch_sum(programs[i].arg) : indirect_sum(programs[i].arg);
}

// The benchmark's workloads, small: what the compiler makes of calls, returns, function pointers,
// a switch, setjmp/longjmp and conditional branches. Each must compute what it does natively; the
// counting build (AARCH64_SHADOW_COUNTERS) also says how each found its branches' targets.
static uint64_t run_fib(uint64_t n) { return fib((unsigned)n); }

static const struct {
    const char *name;
    uint64_t (*entry)(uint64_t);
    uint64_t arg;
} workloads[] = {
    {"fib", run_fib, 18},           {"dispatch", dispatch, 20000},   {"interp", interp, 3000},
    {"unwind", unwind, 500},        {"ret-mono", ret_mono, 20000},   {"ret-poly", ret_poly, 20000},
    {"ind-fixed", ind_fixed, 20000}, {"ind-rotate", ind_rotate, 20000}, {"jcc", jcc, 40000},
};

static void run_workloads(void) {
    static const char *const kinds[AARCH64_COUNT_KINDS] = {
        "ret_stack", "ret_lookup", "ret_bank", "jump_inline", "jump_lookup", "jump_bank",
    };
    for (size_t i = 0; i < sizeof(workloads) / sizeof(workloads[0]); ++i) {
        uint64_t want = workloads[i].entry(workloads[i].arg);
        unsigned was_learned = learned, was_skipped = skipped;
        CHECK_EQ(run((const uint32_t *)(uintptr_t)workloads[i].entry, workloads[i].arg, COMPILED), want);
        memset(state.counts, 0, sizeof(state.counts));
        engine_calls = 0;
        CHECK_EQ(run((const uint32_t *)(uintptr_t)workloads[i].entry, workloads[i].arg, COMPILED), want);
        if (!AARCH64_SHADOW_COUNTERS) continue;
        printf("  %s, %s: engine calls %u, sites learned %u, skipped %u, warm:", mode_names[mode], workloads[i].name,
               engine_calls, learned - was_learned, skipped - was_skipped);
        for (int kind = 0; kind < AARCH64_COUNT_KINDS; ++kind)
            printf(" %s=%llu", kinds[kind], (unsigned long long)state.counts[kind]);
        printf("\n");
    }
}

static void run_mode(void) {
    drop_all();
    for (size_t i = 0; i < sizeof(programs) / sizeof(programs[0]); ++i) {
        uint64_t want = expected(i);
        engine_calls = 0;
        uint64_t cold = run(programs[i].entry, programs[i].arg, programs[i].keep);
        engine_calls = 0;
        uint64_t warm = run(programs[i].entry, programs[i].arg, programs[i].keep);
        if (cold != want || warm != want || engine_calls)
            fprintf(stderr, "  %s, %s: %llu then %llu (expected %llu), %u engine calls warm\n", mode_names[mode],
                    programs[i].name, (unsigned long long)cold, (unsigned long long)warm, (unsigned long long)want,
                    engine_calls);
        CHECK_EQ(cold, want);
        CHECK_EQ(warm, want);
        CHECK_EQ(engine_calls, 0);
    }

    // Inline target sites: one of a single target learns it and is linked to it, one of many skips
    // its compare after SHADOW_INLINE_MISSES others (aarch64_inline_site_learn). Dropping the target's
    // translation puts the link back; the site then goes on through its hit stub, which links it
    // again, as a direct branch is. Pages the guest can write have none.
    unsigned was_learned = learned, was_skipped = skipped, was_missed = missed;
    if (mode != MODE_MUTABLE) {
        drop_all();
        CHECK_EQ(run(guest_mono_blr, 50, KEEP_ALL), 200);
        CHECK_EQ(learned, was_learned + 1);
        CHECK_EQ(skipped, was_skipped);
        size_t linked = link_count;
        uint64_t target_region = (uintptr_t)guest_targets & ~(uint64_t)(FN_CODE_SIZE - 1);
        drop_region(target_region);
        CHECK(link_count < linked);
        engine_calls = 0;
        CHECK_EQ(run(guest_mono_blr, 50, KEEP_ALL), 200);
        CHECK(engine_calls >= 1);
        CHECK_EQ(link_count, linked); // the site's B, and the target's way back, linked again
        CHECK_EQ(learned, was_learned + 1);
        engine_calls = 0;
        CHECK_EQ(run(guest_mono_blr, 50, KEEP_ALL), 200);
        CHECK_EQ(engine_calls, 0);
        CHECK_EQ(run(guest_indirect_x9, 300, KEEP_ALL), indirect_sum(300));
        CHECK_EQ(learned, was_learned + 2);
        CHECK_EQ(missed, was_missed + SHADOW_INLINE_MISSES - 1);
        CHECK_EQ(skipped, was_skipped + 1);
    } else {
        CHECK_EQ(learned, was_learned);
        CHECK_EQ(missed, was_missed);
        CHECK_EQ(skipped, was_skipped);
    }

    // The guest's return address, which the callee sees in x30.
    CHECK_EQ(run(guest_lr_bl, 0, KEEP_ALL), (uintptr_t)guest_lr_bl_site);
    CHECK_EQ(run(guest_lr_blr, 0, KEEP_ALL), (uintptr_t)guest_lr_blr_site);

    // Returns through the return stack alone: with the table emptied (the translations, and the
    // chained calls between them, stay), only the return to guest_exit, which no call pushed, looks
    // its target up. 1000 calls deep the ring has long wrapped, but each entry it still holds is
    // the return address of a call of the same parity, the same one.
    if (mode != MODE_MUTABLE) {
        static const uint64_t depths[] = {60, 1000};
        for (size_t i = 0; i < 2; ++i) {
            CHECK_EQ(run(guest_sum, depths[i], KEEP_ALL), depths[i] * (depths[i] + 1) / 2);
            unpublish_all();
            engine_calls = 0;
            CHECK_EQ(run(guest_sum, depths[i], KEEP_ALL), depths[i] * (depths[i] + 1) / 2);
            CHECK_EQ(engine_calls, 1);
        }
    }

    // Every translation dropped in the middle of a call chain, shallow and deeper than any return
    // stack: the returns go on in the new translations.
    unsigned before = drops;
    CHECK_EQ(run(guest_sum_invalidate, 40, KEEP_ALL), 40 * 41 / 2);
    CHECK_EQ(run(guest_sum_invalidate, 200, KEEP_ALL), 200 * 201 / 2);
    CHECK_EQ(drops, before + 2);
    CHECK_EQ(run(guest_sum, 3000, KEEP_ALL), 3000 * 3001 / 2);
    run_workloads();
}

int main(void) {
    bank = mmap(NULL, BANK_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    guest_stack = mmap(NULL, GUEST_STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (bank == MAP_FAILED || guest_stack == MAP_FAILED || aarch64_build_bank_header(bank, FN_BANK_HEADER_SIZE))
        unexpected("setup");
    __builtin___clear_cache((char *)bank, (char *)bank + FN_BANK_HEADER_SIZE);
    state.dispatch_sp = dispatch_stack + sizeof(dispatch_stack);
    state.table_base = (uintptr_t)table;
    __asm__("mrs %0, tpidr_el0" : "=r"(state.tls)); // the compiled guest code's thread pointer: ours
    aarch64_return_stack_clear(&state);

    for (mode = 0; mode < MODE_COUNT; ++mode) {
        // Each mode translates afresh, after the last one's code.
        bank_used = bank_used ? bank_used : FN_BANK_HEADER_SIZE;
        run_mode();
    }
    printf("%zu programs in %d kinds of pages, %llu translations, %u drops; inline target sites: %u learned, "
           "%u missed, %u skipped\n",
           sizeof(programs) / sizeof(programs[0]) + 4, MODE_COUNT, (unsigned long long)generation, drops, learned,
           missed, skipped);
    munmap(bank, BANK_BYTES);
    return check_result();
}
