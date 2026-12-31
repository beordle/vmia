#ifndef ELF_RUNTIME_ARCH_AARCH64_SHADOW_EMIT_H
#define ELF_RUNTIME_ARCH_AARCH64_SHADOW_EMIT_H

#include "shadow_abi.h"
#include "../inline_site.h"
#include "../window.h"
#include "../../abi/isa_policy.h"
#include "../code_space.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t start_off;
    uint32_t guest_word;
} AArch64LowStubPC;

// One starting word offset per group and byte-sized displacements within each group.
typedef struct {
    uint16_t base[FN_OFFSET_GROUP_COUNT];
    uint8_t delta[FN_CODE_WORDS];
} AArch64CompactOffsets;

_Static_assert(offsetof(AArch64CompactOffsets, delta) == FN_OFFSET_DELTA_START, "FN_OFFSET_DELTA_START");

// Word offsets of the translated instructions. Only one table is allocated for a page.
typedef struct {
    AArch64CompactOffsets *compact;
    uint16_t *words16;
    uint32_t *words32;
} AArch64OffsetMap;

static inline uint32_t aarch64_offset_bytes(const AArch64OffsetMap *map, size_t guest_word) {
    if (map->compact) {
        uint32_t base = map->compact->base[guest_word >> FN_OFFSET_GROUP_SHIFT];
        return (base + map->compact->delta[guest_word]) * 4u;
    }
    return (map->words16 ? map->words16[guest_word] : map->words32[guest_word]) * 4u;
}

void aarch64_offset_map_free(AArch64OffsetMap map);

typedef struct AArch64ShadowPage {
    // The inline lookup's copy of a compact offset map (aarch64_page_take_offsets): offsets.compact
    // points here then.
    AArch64CompactOffsets compact;
    uint64_t guest_page;
    uintptr_t shadow_base;
    AArch64OffsetMap offsets;
    uint64_t generation;
    uint64_t lookup_gen; // generation, or FN_LOOKUP_GEN_NEVER without a compact map
    size_t shadow_bytes;
    size_t main_code_bytes;
    AArch64LowStubPC *stub_pcs;
    size_t stub_pc_count;
    // What the guest page held when it was translated, so that the translation is reused only for
    // the same contents (aarch64_page_same_source): a page the guest can write keeps a malloc'ed
    // copy, from which it was translated, as the guest may change the page meanwhile; an immutable
    // page (aarch64_translate_page's `immutable`) keeps only the SHA-256 digest, and snapshot is
    // NULL.
    uint32_t *snapshot;
    unsigned char digest[32];
    int immutable;
    struct AArch64CodeBank *bank;
    struct AArch64ShadowPage *next_in_bank;
    struct AArch64ShadowPage *next_in_bucket;
    // The instance's region of a unit of a shared bank (engine/shadow/share.h), 0 for the engine's
    // own translation.
    uint32_t share_region;
    // Direct branches and inline sites currently linked into this unit; undone in O(in-degree)
    // when evicted from the table (write-watch drop_code, IC IVAU verify_code, invalidate, retire).
    struct AArch64DirectPatch *in_patches;
    // Non-zero when offsets (non-compact) and stub_pcs point directly into an immutable shared/AOT
    // bank rather than heap copies owned by this page record.
    uint8_t borrowed_meta;
    // Non-zero when `digest` was not computed (e.g. a JIT-published shared immutable unit whose
    // region is validated by file/content identity and dropped wholesale on any region change).
    uint8_t no_digest;
} AArch64ShadowPage;

_Static_assert(offsetof(AArch64ShadowPage, compact) == FN_PAGE_COMPACT, "FN_PAGE_COMPACT");
_Static_assert(offsetof(AArch64ShadowPage, guest_page) == FN_PAGE_GUEST, "FN_PAGE_GUEST");
_Static_assert(offsetof(AArch64ShadowPage, shadow_base) == FN_PAGE_SHADOW, "FN_PAGE_SHADOW");
_Static_assert(offsetof(AArch64ShadowPage, offsets.compact) == FN_PAGE_COMPACT_OFFSETS, "FN_PAGE_COMPACT_OFFSETS");
_Static_assert(offsetof(AArch64ShadowPage, offsets.words16) == FN_PAGE_OFFSETS16, "FN_PAGE_OFFSETS16");
_Static_assert(offsetof(AArch64ShadowPage, offsets.words32) == FN_PAGE_OFFSETS32, "FN_PAGE_OFFSETS32");
_Static_assert(offsetof(AArch64ShadowPage, generation) == FN_PAGE_GEN, "FN_PAGE_GEN");
_Static_assert(offsetof(AArch64ShadowPage, lookup_gen) == FN_PAGE_LOOKUP_GEN, "FN_PAGE_LOOKUP_GEN");
_Static_assert(offsetof(AArch64ShadowPage, immutable) == FN_PAGE_IMMUTABLE, "FN_PAGE_IMMUTABLE");

// Hints local to one dispatch thread. Only a matching published generation
// makes the saved operation address usable again.
typedef struct {
    uint64_t pc, generation;
    uintptr_t op;
} AArch64ThreadedTarget;

enum { FN_THREADED_RETURNS = 8 };
typedef struct {
    uint64_t generation;
    unsigned top;
    AArch64ThreadedTarget returns[FN_THREADED_RETURNS];
} AArch64ThreadedCache;

// The guest's registers while its thread runs in the threaded tier (arch/aarch64/threaded.h), not
// in the host's: x[31] reads as zero, sp as saved_sp (the host address of the guest's stack in a
// window), nzcv as saved_nzcv. A thread's registers are here while `active`, and in saved_x and
// the rest (as for translated code) whenever the tier calls out of it (aarch64_threaded_save).
typedef struct {
    uint64_t x[32];
    uint64_t sp, nzcv, fpcr, fpsr;
    _Alignas(16) unsigned char v[32][16];
    // The guest pc: the next one to run once the tier leaves, or the engine enters it
    // (aarch64_shadow_enter_locked); the instruction's own while it may fault or trap.
    uint64_t pc;
    // The exclusive monitor (LDXR, STXR as a compare-and-swap): the host address of the open
    // access (0: none), how many bytes (16: a pair of 64-bit registers), and what it read.
    uintptr_t monitor;
    unsigned monitor_size;
    uint64_t monitor_value[2];
    int active;
    // A host kick may arrive inside a gadget. Consume it at the next dispatch boundary.
    _Atomic int interrupt_pending;
    AArch64ThreadedCache cache;
} AArch64ThreadedRegs;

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
    uint64_t offset_target;
    _Alignas(16) unsigned char saved_v[32][16];
    uint64_t branch_target; // FN_BRANCH_TARGET
    uint64_t ret_top;                  // FN_RET_TOP
    uint64_t ret_stack[FN_RET_SLOTS][2]; // FN_RET_STACK: guest return address, host address
    uint64_t counts[FN_COUNT_SLOTS];     // FN_COUNTS: the counting build's (AArch64CountKind)
    uint64_t sync_flo, sync_hi;          // FN_SYNC_FLO, FN_SYNC_HI: code named by IC IVAU
    uint64_t guest_aprr;                 // FN_GUEST_APRR: virtualized Darwin APRR_EL0 (S3_6_C15_C1_5)
    int64_t cntvct_offset;               // FN_CNTVCT_OFFSET: virtualized CNTVCT_EL0 tick offset
    // Protected by the engine lock: the engine's return generation the thread's return stack is of
    // (engine/shadow/aarch64.c, drop_return_stacks), and the guest pc of the thread's last
    // aarch64_shadow_save_context.
    uint64_t ret_gen;
    uint64_t context_pc;
    // The engine's epoch the thread may run code of (engine/shadow/aarch64.c, collect_banks):
    // written by the thread, under the engine lock or as it looks a translation up without it
    // (lookup_unlocked), and read by others under the lock. An entry stays pinned until the
    // thread leaves translated code.
    uint64_t shadow_epoch;
    _Atomic(int) shadow_reentry;
    _Atomic(uint32_t) shadow_parked;
    struct AArch64ThreadState *shadow_next;
    struct AArch64ThreadState **shadow_link;
    // The engine of the guest address space the thread runs in (engine/shadow/aarch64.h,
    // aarch64_shadow_thread_attach).
    struct AArch64ShadowSpace *engine;
    // Protected by the engine lock: the code spaces the thread translates into
    // (engine/shadow/code_space.h), in a bank for code the guest cannot change ([0]) and in one for
    // code it can ([1]). A new thread's are zero (no space).
    ShadowCodeSpace spaces[2];
    // The guest window the thread runs in (arch/window.h), NULL for none: saved_sp is then the host
    // address of the guest's stack pointer, and fixed_bias the window's base (a chunked window's
    // delta table).
    const GuestWindow *window;
    // A fault of translated code the worker took and left for the thread's safe point
    // (engine/shadow/aarch64.h, aarch64_shadow_defer_fault): its Linux signal (0: none), code and
    // address as the host reported it, which the engine makes the guest's there.
    int fault_signal, fault_code;
    uint64_t fault_address, fault_esr;
    // Protected by the engine lock: the code space of the instance's shared banks the thread
    // translates shared units into (engine/shadow/aarch64.c, "Shared translations").
    ShadowCodeSpace shared_space;
    // The thread's registers in the threaded tier (arch/aarch64/threaded.h), when its engine runs
    // that (no code is generated); unused by translated code.
    AArch64ThreadedRegs threaded;
    // Lazily allocated Apple AMX register file (arch/aarch64/amx.h) for software emulation
    // when running on non-Apple hosts or with --debug amx-emu.
    struct AArch64AmxState *amx;
} AArch64ThreadState;

// EL0 data addresses may carry a tag in bits 63:56. Bit 55 is part of the address.
enum { AARCH64_TBI_ADDRESS_BITS = 56 };
static inline uint64_t aarch64_untag_address(uint64_t address) {
    return address & ((UINT64_C(1) << AARCH64_TBI_ADDRESS_BITS) - 1);
}

// A chunked window's reverse lookup uses the address while the returned SP keeps its tag.
static inline uint64_t aarch64_window_guest_sp(const GuestWindow *window, uint64_t sp) {
    if (!window) return sp;
    uint64_t address = guest_window_chunked(window) ? aarch64_untag_address(sp) : sp;
    return guest_window_guest(window, (uintptr_t)address) + (sp - address);
}
static inline uint64_t aarch64_guest_sp(const AArch64ThreadState *state) {
    return aarch64_window_guest_sp(state->window, state->saved_sp);
}
static inline void aarch64_set_guest_sp(AArch64ThreadState *state, uint64_t sp) {
    const GuestWindow *window = state->window;
    uint64_t address = window && guest_window_chunked(window) ? aarch64_untag_address(sp) : sp;
    state->saved_sp = window ? guest_window_host(window, address) + (sp - address) : sp;
}
// saved_x and the rest from saved_sp on hold the guest's registers only from a trampoline to the
// return into translated code: meanwhile translated code may use saved_x[n] to keep xn while it
// borrows the register (shadow_emit.c's LSE emulation).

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
_Static_assert(offsetof(AArch64ThreadState, offset_target) == FN_OFFSET_TARGET, "FN_OFFSET_TARGET");
_Static_assert(offsetof(AArch64ThreadState, saved_v) == FN_SAVED_V, "FN_SAVED_V");
_Static_assert(offsetof(AArch64ThreadState, branch_target) == FN_BRANCH_TARGET, "FN_BRANCH_TARGET");
_Static_assert(offsetof(AArch64ThreadState, ret_top) == FN_RET_TOP, "FN_RET_TOP");
_Static_assert(offsetof(AArch64ThreadState, ret_stack) == FN_RET_STACK, "FN_RET_STACK");
_Static_assert(offsetof(AArch64ThreadState, counts) == FN_COUNTS, "FN_COUNTS");
_Static_assert(offsetof(AArch64ThreadState, sync_flo) == FN_SYNC_FLO, "FN_SYNC_FLO");
_Static_assert(offsetof(AArch64ThreadState, sync_hi) == FN_SYNC_HI, "FN_SYNC_HI");
_Static_assert(offsetof(AArch64ThreadState, guest_aprr) == FN_GUEST_APRR, "FN_GUEST_APRR");
_Static_assert(offsetof(AArch64ThreadState, cntvct_offset) == FN_CNTVCT_OFFSET, "FN_CNTVCT_OFFSET");
_Static_assert(FN_RET_STACK + 16 * FN_RET_SLOTS + 8 < 32768 && (FN_RET_SLOTS & (FN_RET_SLOTS - 1)) == 0,
               "the return stack is a power of two of entries in reach of a scaled 12-bit offset");
_Static_assert(FN_COUNTS + 8 * FN_COUNT_SLOTS < 32768, "the counts are in reach of a scaled 12-bit offset");

// The counting build (AARCH64_SHADOW_COUNTERS=1, as X86_SHADOW_COUNTERS: tests/perf/README.md):
// translated code counts, in its thread's AArch64ThreadState.counts, how each return and each other
// indirect branch found its target; the engine adds them to its statistics (aarch64_shadow_stats).
// Misses, the engine's own lookups, are counted in every build (AArch64ShadowStats.indirect_misses).
// The translated code of a counting build is slower: it measures nothing but these.
#ifndef AARCH64_SHADOW_COUNTERS
#define AARCH64_SHADOW_COUNTERS 0
#endif
typedef enum {
    AARCH64_COUNT_RET_STACK,   // a RET, from the return stack
    AARCH64_COUNT_RET_LOOKUP,  // a RET, from its inline lookup
    AARCH64_COUNT_RET_BANK,    // a RET, from its lookup's rare case in the bank header (FN_BANK_HIT)
    AARCH64_COUNT_JUMP_INLINE, // a BR or BLR, its target its inline site's first one
    AARCH64_COUNT_JUMP_LOOKUP, // a BR or BLR, from its inline lookup
    AARCH64_COUNT_JUMP_BANK,   // a BR or BLR, from FN_BANK_HIT
    AARCH64_COUNT_KINDS,
} AArch64CountKind;
_Static_assert(AARCH64_COUNT_KINDS <= FN_COUNT_SLOTS, "FN_COUNT_SLOTS");

// The thread's return stack forgets every entry. Its own thread or, with the engine's lock, another
// one meanwhile: each guest address is stored whole, and the newest entry stays where it is.
static inline void aarch64_return_stack_clear(AArch64ThreadState *state) {
    for (int slot = 0; slot < FN_RET_SLOTS; ++slot)
        __atomic_store_n(&state->ret_stack[slot][0], (uint64_t)FN_RET_DEAD, __ATOMIC_RELAXED);
}

// The guest window modes (AArch64TranslateRequest.window; shadow_emit.c, "Guest windows").
enum {
    AARCH64_WINDOW_NONE = 0,
    AARCH64_WINDOW_LINEAR = 1,    // host address = x27 + the guest's 64-bit address: a window of any size
    AARCH64_WINDOW_LINEAR_4G = 2, // x27 + its low 32 bits ([x27, wN, uxtw]): a window of 4 GiB holds
                                  // every access the guest can make
    AARCH64_WINDOW_CHUNKED = 3,   // the address + the delta of its chunk, from the table at x27
};

typedef struct {
    const uint32_t *source;      // FN_CODE_WORDS guest instructions
    uint64_t guest_page;         // aligned guest page base
    uintptr_t bank_base;         // executable bank base (holds trampolines at offset 0)
    uintptr_t shadow_base;       // target address where emitted shadow code will be placed
    uintptr_t fixed_bias;        // host_bias for guest addresses < 4 GiB: the threaded tier's; the code reads x27
    int darwin_syscalls;         // non-zero: Darwin SVC #0x80, TPIDRRO_EL0 TLS, and arm64e PAC/AUT
    int redirect_low_window;     // non-zero to redirect < 4 GiB memory accesses via x27 (fixed_bias)
    unsigned fixed_window_bits; // optional window size as a power of two, default 32
    unsigned fixed_window_tail_bits; // optional unredirected tail, as a power of two
    int immutable;               // non-zero for read-only RX code pages (enables direct cross-page patching)
    const GuestCpuModel *cpu;    // what MRS of the CPU ID registers reads; NULL for the armv8 baseline
    const GuestIsaPolicy *isa;   // the instruction set the guest is held to (insn_isa.h); NULL: none
    const uint64_t *breakpoints; // optional guest PCs that trap with FN_TRAP_DEBUG_BREAK
    size_t breakpoint_count;
    int single_step;             // non-zero: execute only single_step_pc, then trap with FN_TRAP_DEBUG_STEP
    uint64_t single_step_pc;
    // The bytes of code there is room for at shadow_base; 0: FN_MAX_TRANSLATION_WORDS words, what
    // any page fits in.
    size_t max_code_bytes;
    // Non-zero for a page translated ahead of time (with `immutable`), whose code nothing writes
    // once it is placed, as a host that forbids writing code (iOS) requires: its BR and BLR have no
    // inline target site (shadow_emit.c, "Inline target sites", which the engine learns by
    // rewriting it), and the stub of each direct branch out of the page looks its target up, as a
    // writable page's does, instead of asking the engine to link the branch (FN_BANK_DIRECT). The
    // branches out are reported (AArch64TranslateResult.exits): whoever lays the translations out
    // links them there (aarch64_link_direct_exit), before anything runs. Decided as the page is
    // translated: the code of a page without it is the same, word for word.
    int ahead_of_time;
    // Code of a guest window (arch/window.h; shadow_emit.c, "Guest windows"), an AARCH64_WINDOW_*
    // (0: none): x27 holds the window's base (FN_FIXED_BIAS, 4 GiB aligned), or a chunked window's
    // delta table (GuestWindow.delta), every access of guest memory adds what it gives, and SP is
    // the host address of the guest's stack pointer. A chunked window's chunks are 2^window_shift
    // bytes, 12 <= window_shift <= 40. Not with redirect_low_window. Decided as the page is
    // translated: the code of a page without it is the same, word for word.
    int window;
    unsigned window_shift;
    // Threaded tier only. The source is also readable as private data
    // for the lifetime of this publication. Never implies another unit.
    int fold_literals;
    // Non-zero when the host CPU supports native Apple Silicon AMX passthrough;
    // zero traps AMX instructions (FN_TRAP_AMX) to the portable software emulator.
    int host_amx;
} AArch64TranslateRequest;

// A direct branch out of a page translated ahead of time: the B at branch_offset bytes from the
// translation's start, which goes to the branch's stub until it is linked, and the guest pc it goes
// to.
typedef struct {
    uint32_t branch_offset;
    uint64_t target_pc;
} AArch64DirectExit;

typedef struct {
    uint32_t *code;              // caller frees with free()
    size_t code_bytes;           // exact emitted byte length
    size_t main_code_bytes;      // byte boundary where cold stubs begin
    AArch64OffsetMap offsets; // FN_CODE_WORDS entries; caller frees with aarch64_offset_map_free()
    AArch64LowStubPC *stub_pcs;  // sorted cold stub guest-word map; caller frees with free()
    size_t stub_pc_count;
    // The page's direct branches out, when it was translated ahead of time
    // (AArch64TranslateRequest.ahead_of_time); NULL otherwise. Caller frees with free().
    AArch64DirectExit *exits;
    size_t exit_count;
} AArch64TranslateResult;

// Configure whether the host CPU supports hardware FEAT_PAuth (PAC/AUT/XPAC/LDRAA/BLRAA/RETAA).
// When non-zero, PAC instructions pass through to hardware; when zero (e.g. Raspberry Pi 4/5,
// Graviton2), PAC* is lowered to NOP and AUT*/XPAC*/LDRAA/RETAA strip upper 16 PAC tag bits.
void aarch64_shadow_set_host_pauth(int supported);

// Assembly entrypoints provided by shadow_entry.S
extern void aarch64_shadow_enter_asm(AArch64ThreadState *state, uintptr_t shadow_pc) __attribute__((noreturn));
extern const unsigned char aarch64_shadow_bank_indirect[], aarch64_shadow_bank_direct[], aarch64_shadow_bank_hit[],
    aarch64_shadow_bank_miss[], aarch64_shadow_bank_fast_ret[], aarch64_shadow_bank_indirect_end[];
extern void aarch64_shadow_dispatch_indirect(void);
extern void aarch64_shadow_direct_trampoline(void);
extern void aarch64_shadow_learn_trampoline(void);
extern void aarch64_shadow_syscall_trampoline(void);
extern void aarch64_shadow_trap_trampoline(void);
// Where a worker steers a thread interrupted in translated code, its guest pc in FN_TRAP_ARG: it
// calls the worker's aarch64_shadow_handle_async_signal (engine/shadow/aarch64.h, "Safe points").
extern void aarch64_shadow_async_signal_trampoline(void);

// Host callbacks invoked by shadow_entry.S on cold misses, syscalls, and traps. Each returns the
// shadow address to go on at, with the guest's registers as `state` then holds them. A trap
// (FN_TRAP_*) stops at the guest instruction at guest_pc, with the registers as they were before it.
uintptr_t aarch64_shadow_resolve_indirect(AArch64ThreadState *state, uint64_t guest_pc);
uintptr_t aarch64_shadow_resolve_direct(AArch64ThreadState *state, uintptr_t patch_site, uint64_t guest_pc);
// An inline target site whose entry word is at `site` went to guest_pc, not its first target
// (FN_BANK_LEARN): the engine learns or counts it (aarch64_inline_site_learn).
uintptr_t aarch64_shadow_resolve_learn(AArch64ThreadState *state, uintptr_t site, uint64_t guest_pc);
uintptr_t aarch64_shadow_handle_async_signal(AArch64ThreadState *state, uint64_t guest_pc);
uintptr_t aarch64_shadow_handle_syscall(AArch64ThreadState *state, uint64_t next_pc);
uintptr_t aarch64_shadow_handle_trap(AArch64ThreadState *state, uint64_t guest_pc, uint64_t kind);

uint32_t aarch64_encode_b(int64_t delta_words);

// Links a direct branch out of a page translated ahead of time (AArch64DirectExit): `branch` is
// its B, which lies at host address `at` once placed, and `target` the translation of its target
// pc. 0 when linked; -1 when the target is out of the B's ±128 MiB, and the branch keeps going to
// its stub, which looks the target up.
int aarch64_link_direct_exit(uint32_t *branch, uintptr_t at, uintptr_t target);

// ---- Inline target sites (shadow_emit.c, "Inline target sites"; ../inline_site.h) ----------------
//
// The first target the site compares with until the engine learns one: no BR can go there.
#define AARCH64_INLINE_UNLEARNED UINT64_MAX

// The words of the inline target site whose entry word is at `site`, which the engine rewrites,
// each one 4-byte store while other threads run them: the entry (a B to the compare while the site
// compares, a NOP once it is skipped), its first target (8 bytes), how many other targets it took,
// and the B that leaves on a hit (to the site's hit stub, or linked to the first target's
// translation).
typedef struct {
    uint32_t *entry;
    uint32_t *first;
    uint32_t *misses;
    uint32_t *link;
} AArch64InlineSite;

// Whether `site` is the entry of an inline target site that still compares; its words in *out.
int aarch64_inline_site(uintptr_t site, AArch64InlineSite *out);

typedef enum {
    AARCH64_SITE_KEPT,    // nothing changed: the target is the site's first one
    AARCH64_SITE_LEARNED, // the target is the site's first one now: link `link` to its translation
    AARCH64_SITE_MISSED,  // another target, counted
    AARCH64_SITE_SKIPPED, // the site compares no more
} AArch64SiteLearn;

// The site went to `target` through its learn stub (FN_BANK_LEARN): learns it as its first target
// when it has none yet and `linkable` (the engine can link the site's B to the target's
// translation), counts it otherwise, and skips the site's compare at SHADOW_INLINE_MISSES or when
// the first target cannot be linked. Writes through `patch` (AArch64ShadowHost.patch_code), its
// first target before anything links B, so that a thread that sees B linked compares with it or
// with AARCH64_INLINE_UNLEARNED.
AArch64SiteLearn aarch64_inline_site_learn(const AArch64InlineSite *site, uint64_t target, int linkable,
                                           void (*patch)(uint32_t *word, uint32_t value));
int aarch64_build_bank_header(void *header_buf, size_t header_bytes);
// Gives `page` the offset map aarch64_translate_page returned for it, with its generation (which
// the page must not change after): a compact map is copied into the page, where translated code's
// inline lookups read it, and freed. aarch64_page_free_offsets frees what the page then holds.
void aarch64_page_take_offsets(AArch64ShadowPage *page, AArch64OffsetMap offsets, uint64_t generation);
void aarch64_page_borrow_offsets(AArch64ShadowPage *page, AArch64OffsetMap offsets, uint64_t generation);
void aarch64_page_free_offsets(AArch64ShadowPage *page);
// 0; 1 when the code does not fit in req->max_code_bytes, though it may in more room (at most
// FN_MAX_TRANSLATION_WORDS words); -1 when the page cannot be translated.
int aarch64_translate_page(const AArch64TranslateRequest *req, AArch64TranslateResult *out);
// Whether `page` was translated from a guest page that holds `source` and is as immutable as
// `immutable`. `digest` is the SHA-256 digest of source when immutable is set (unused otherwise):
// callers that compare several pages compute it once.
int aarch64_page_same_source(const AArch64ShadowPage *page, const uint32_t *source, int immutable,
                             const unsigned char digest[32]);
uint64_t aarch64_shadow_guest_pc(const AArch64ShadowPage *page, uintptr_t host_pc);
// Whether `host_pc`, in the page's translation, is where the translation of one of its guest
// instructions starts, which only a safe point may interrupt the thread at (engine/shadow/
// aarch64.h); its guest pc in *guest_pc when it is.
int aarch64_shadow_guest_pc_exact(const AArch64ShadowPage *page, uintptr_t host_pc, uint64_t *guest_pc);

#endif
