#include "shadow_emit.h"
#include "shadow_emit_internal.h"
#include "window.h"
#include "compat.h"
#include "decode.h"
#include "insn_policy.h"

#include <assert.h>
#include <cpuid.h>
#ifndef bit_BMI2
#define bit_BMI2 (1u << 8)
#endif
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    // Room kept for the block's exit stubs: up to X86_MAX_BLOCK_EXITS, each with an inline table
    // probe when the block is mutable, and an inline target site's.
    X86_BLOCK_TAIL_BYTES = 256 * (X86_MAX_BLOCK_EXITS + 1),
    // Room kept for the check of a block that checks its source (emit_source_check): at most 19
    // bytes for each 4 of X86_CHECK_MAX_GUEST_BYTES and one more 4, and its way in and out.
    X86_CHECK_TAIL_BYTES = 19 * (X86_CHECK_MAX_GUEST_BYTES / 4 + 1) + 256,
};

#if X86_SHADOW_COUNTERS
uint64_t x86_64_site_counts[X86_SITE_KINDS][X86_FOUND_WAYS];
#endif

// Emit: <op> reg, [rsp + disp] for a 64-bit opcode taking a ModRM memory operand: 0x89 stores reg,
// 0x8b loads it, 0x8d with reg 4 moves RSP (`lea`, which leaves RFLAGS alone).
// A displacement other than 0 is a disp32 even where a disp8 would do: shorter code moved the
// branches of hot blocks (ret's lookup) across 32-byte lines, and fib in tests/perf/calls.c took
// 10% longer on Linux.
static void emit_rsp_mem(X86Emit *e, uint8_t opcode, unsigned reg, int32_t disp) {
    eb(e, 0x48u | ((reg >> 3) << 2));
    eb(e, opcode);
    eb(e, (!disp ? 0x04u : 0x84u) | ((reg & 7u) << 3)); // rm=4: a SIB
    eb(e, 0x24u);                                       // SIB: base=rsp, no index
    if (disp) eu32(e, (uint32_t)disp);
}
static void emit_store_rsp(X86Emit *e, unsigned reg, int32_t disp) { emit_rsp_mem(e, 0x89u, reg, disp); }
static void emit_load_rsp(X86Emit *e, unsigned reg, int32_t disp) { emit_rsp_mem(e, 0x8bu, reg, disp); }
static void emit_move_rsp(X86Emit *e, int32_t by) {
    if (by) emit_rsp_mem(e, 0x8du, 4, by);
}

// Emit: <op> reg, [base + disp32] (64-bit).
static void emit_mem_disp32(X86Emit *e, uint8_t opcode, unsigned reg, unsigned base, int32_t disp) {
    eb(e, 0x48u | ((reg >> 3) << 2) | (base >> 3));
    eb(e, opcode);
    eb(e, 0x80u | ((reg & 7u) << 3) | (base & 7u));
    if ((base & 7u) == 4) eb(e, 0x24u); // SIB, no index
    eu32(e, (uint32_t)disp);
}

// Emit: mov reg, [base + disp8] (base must not be 4/12/5/13 when disp8==0, use disp8 always!)
static void emit_load_mem_disp8(X86Emit *e, unsigned dst, unsigned base, int8_t disp8) {
    eb(e, 0x48u | ((dst >> 3) << 2) | (base >> 3));
    eb(e, 0x8bu);
    if ((base & 7u) == 4) {
        eb(e, 0x44u | ((dst & 7u) << 3));
        eb(e, 0x24u);
    } else {
        eb(e, 0x40u | ((dst & 7u) << 3) | (base & 7u));
    }
    eb(e, (uint8_t)disp8);
}

#ifdef __APPLE__
uint32_t x86_darwin_state_offset;
#endif

// Load the thread state from Darwin pthread TSD or the self-referencing host thread block.
static void emit_load_thread_state(X86Emit *e, unsigned reg) {
    if (e->window && e->window != X86_WINDOW_SLOT && e->window != X86_WINDOW_REG) { // GS is the window's base
        x86_window_load_thread_state(e, reg);
        return;
    }
    eb(e, 0x65u);                     // GS prefix
    eb(e, 0x48u | ((reg >> 3) << 2)); // REX.W | REX.R
    eb(e, 0x8bu);
    eb(e, 0x04u | ((reg & 7u) << 3)); // mod=00, rm=4 (SIB)
    eb(e, 0x25u);                     // SIB disp32
#ifdef __APPLE__
    eu32(e, x86_darwin_state_offset);
#else
    eu32(e, X86_THREAD_BLOCK_SELF);
    emit_load_mem_disp8(e, reg, reg, X86_THREAD_BLOCK_STATE);
#endif
}

static void emit_store_mem_disp8(X86Emit *e, unsigned base, int8_t disp8, unsigned src) {
    eb(e, 0x48u | ((src >> 3) << 2) | (base >> 3));
    eb(e, 0x89u);
    if ((base & 7u) == 4) {
        eb(e, 0x44u | ((src & 7u) << 3));
        eb(e, 0x24u);
    } else {
        eb(e, 0x40u | ((src & 7u) << 3) | (base & 7u));
    }
    eb(e, (uint8_t)disp8);
}

static void emit_jmp_abs_via_disp_tramp(X86Emit *e, uintptr_t target) {
    int64_t cur_next = (int64_t)(e->shadow_base + e->len + 5);
    int64_t delta = (int64_t)target - cur_next;
    if (delta >= INT32_MIN && delta <= INT32_MAX) {
        eb(e, 0xe9u);
        eu32(e, (uint32_t)(int32_t)delta);
    } else {
        // jmp qword ptr [rip + 0]; .quad target (14 bytes, zero regs clobbered!)
        eb(e, 0xffu); eb(e, 0x25u); eu32(e, 0);
        eu64(e, target);
    }
}

// The disp32 of a RIP-relative operand, here, that addresses the 8-byte literal `value` (same_as
// -1) or the earlier literal `same_as` (emit_literals places them after the code): the literal's
// index, -1 when the block has no room for another.
static int emit_literal_disp(X86Emit *e, uint64_t value, int same_as) {
    if (e->literal_count == X86_MAX_BLOCK_LITERALS) {
        e->overflow = 1;
        eu32(e, 0);
        return -1;
    }
    int index = (int)e->literal_count++;
    e->literals[index].disp_pos = e->len;
    e->literals[index].value = value;
    e->literals[index].same_as = same_as;
    eu32(e, 0);
    return index;
}

// Pushes the guest return address of a call, without touching RFLAGS or any register: one 8-byte
// store, so the callee's `ret`, which reads it back with one 8-byte load, gets it by store
// forwarding (two 4-byte stores would make that load wait for them to reach the cache).
static void emit_push_guest_ret(X86Emit *e, uint64_t ret_rip) {
    if ((uint64_t)(int64_t)(int32_t)ret_rip == ret_rip) {
        eb(e, 0x68u); eu32(e, (uint32_t)ret_rip); // push imm32 (sign-extended)
        return;
    }
    eb(e, 0xffu); eb(e, 0x35u); // push qword ptr [rip + disp32], placed by emit_literals
    emit_literal_disp(e, ret_rip, -1);
}

// Each literal at an 8-byte boundary, so that the engine can change one with a single store that
// other threads read whole (the compare of an inline target site, emit_inline_compare).
static void emit_literals(X86Emit *e) {
    while ((e->shadow_base + e->len) % 8) eb(e, 0xccu);
    size_t placed[X86_MAX_BLOCK_LITERALS];
    for (size_t i = 0; i < e->literal_count; ++i) {
        int same_as = e->literals[i].same_as;
        if (same_as < 0) {
            placed[i] = e->len;
            eu64(e, e->literals[i].value);
        } else {
            placed[i] = placed[same_as];
        }
        size_t at = e->literals[i].disp_pos;
        int32_t disp = (int32_t)(placed[i] - (at + 4));
        if (!e->overflow) memcpy(e->buf + at, &disp, 4);
    }
}

// Where an indirect branch keeps guest registers while it looks up its target: the STAGE_BYTES
// below the guest's red zone, which is the 128 bytes below the guest's RSP after the branch (as
// after a `call` or `ret`): guest rax, rcx and rdx, and the target, from the lowest. Where the
// host builds exception frames on the thread's stack (frames_on_stack: Windows, for a fault or a
// single step), RSP is STAGE_BYTES below the guest's meanwhile, so that no frame lands on them
// (moving RSP takes `lea`, which leaves RFLAGS alone); only the jump to the target then reads a
// slot below RSP (emit_staging_jump). Elsewhere RSP stays, which costs nothing.
enum { STAGE_BYTES = 160, STAGE_TARGET = 0, STAGE_RDX = 8, STAGE_RCX = 16, STAGE_RAX = 24 };

// How far RSP is below the guest's while an indirect branch looks up its target.
static int32_t stage_lowering(const X86Emit *e) { return e->frames_on_stack && !e->compat ? STAGE_BYTES : 0; }
// A staging slot, from RSP meanwhile.
static int32_t stage_slot(const X86Emit *e, int32_t slot) { return slot - STAGE_BYTES + stage_lowering(e); }

// Whether the block's indirect branch or return compares its target inline first
// (emit_inline_compare): an immutable block's, unless it is translated ahead of time, whose code
// the engine never rewrites to learn the site's target (X86TranslateRequest.ahead_of_time).
static int inline_sites(const X86Emit *e) { return e->immutable && !e->ahead_of_time; }

// Emit: mov dst, src (64-bit).
static void emit_mov_rr(X86Emit *e, unsigned dst, unsigned src) {
    eb(e, (uint8_t)(0x48u | ((src >> 3) << 2) | (dst >> 3)));
    eb(e, 0x89u);
    eb(e, (uint8_t)(0xc0u | ((src & 7u) << 3) | (dst & 7u)));
}

// The register a staging slot is in 32-bit code: r8 to r11 (STAGE_TARGET to STAGE_RAX).
static unsigned stage_register(int32_t slot) { return 8u + (unsigned)slot / 8u; }

// Sets aside `reg` in staging slot `slot` (STAGE_*), and has it back: below RSP, or in its
// register in 32-bit code.
static void stage_store(X86Emit *e, unsigned reg, int32_t slot) {
    if (e->compat) emit_mov_rr(e, stage_register(slot), reg);
    else emit_store_rsp(e, reg, stage_slot(e, slot));
}
static void stage_load(X86Emit *e, unsigned reg, int32_t slot) {
    if (e->compat) emit_mov_rr(e, reg, stage_register(slot));
    else emit_load_rsp(e, reg, stage_slot(e, slot));
}

// Emit: lea rsp, [rsp + STAGE_BYTES] (frames_on_stack); jmp [rsp - STAGE_BYTES]: back to the
// guest's RSP, and to the target in the staging area. Always these bytes, which
// x86_64_staging_jump recognizes.
static const unsigned char STAGING_LEA[] = {0x48, 0x8d, 0xa4, 0x24, 0xa0, 0x00, 0x00, 0x00};
static const unsigned char STAGING_JMP[] = {0xff, 0xa4, 0x24, 0x60, 0xff, 0xff, 0xff};
_Static_assert(STAGE_BYTES == 0xa0 && STAGE_TARGET == 0, "STAGING_LEA and STAGING_JMP encode them");
static void emit_staging_jump(X86Emit *e) {
    if (e->compat) { // jmp r8, the target's register
        eb(e, 0x41u); eb(e, 0xffu); eb(e, (uint8_t)(0xe0u | (stage_register(STAGE_TARGET) & 7u)));
        return;
    }
    if (e->frames_on_stack) ebytes(e, STAGING_LEA, sizeof STAGING_LEA);
    ebytes(e, STAGING_JMP, sizeof STAGING_JMP);
}

static int bytes_at(const unsigned char *pc, const unsigned char *bytes, size_t n) {
    for (size_t i = 0; i < n; ++i) // one by one: past a mismatch there may be no code
        if (pc[i] != bytes[i]) return 0;
    return 1;
}

int x86_64_staging_jump(const unsigned char *pc, uint64_t *rip, uint64_t *rsp) {
    uint64_t target;
    if (bytes_at(pc, STAGING_LEA, sizeof STAGING_LEA) &&
        bytes_at(pc + sizeof STAGING_LEA, STAGING_JMP, sizeof STAGING_JMP)) {
        memcpy(&target, (const void *)(uintptr_t)(*rsp + STAGE_TARGET), 8);
        *rsp += STAGE_BYTES;
    } else if (bytes_at(pc, STAGING_JMP, sizeof STAGING_JMP)) {
        memcpy(&target, (const void *)(uintptr_t)(*rsp - STAGE_BYTES + STAGE_TARGET), 8);
    } else {
        return 0;
    }
    *rip = target;
    return 1;
}

// Emit: <op> reg, [rip + target] (opcode 0x8b loads, 0x89 stores; 64-bit).
static void emit_rip_mem(X86Emit *e, uint8_t opcode, unsigned reg, uintptr_t target) {
    int64_t disp = (int64_t)target - (int64_t)(e->shadow_base + e->len + 7);
    if (disp < INT32_MIN || disp > INT32_MAX) e->overflow = 1;
    eb(e, 0x48u | ((reg >> 3) << 2));
    eb(e, opcode);
    eb(e, 0x05u | ((reg & 7u) << 3));
    eu32(e, (uint32_t)(int32_t)disp);
}

// Emit: reg = `target`, a host address of the block's or of its bank's (shadow_base's frame): as a
// constant, or, for position-independent code, from RIP (X86TranslateRequest.position_independent),
// which makes it the address where the code runs.
static void emit_code_address(X86Emit *e, unsigned reg, uintptr_t target) {
    if (e->position_independent) emit_rip_mem(e, 0x8du, reg, target); // lea reg, [rip + target]
    else emit_movabs(e, reg, target);
}

// Emit: jrcxz <label placed later>; returns where its rel8 goes, for patch_rel8.
static size_t emit_jrcxz(X86Emit *e) {
    eb(e, 0xe3u);
    eb(e, 0);
    return e->len - 1;
}

static void patch_rel8(X86Emit *e, size_t at) {
    size_t distance = e->len - (at + 1);
    if (distance > 127) e->overflow = 1;
    else if (!e->overflow) e->buf[at] = (uint8_t)distance;
}

static void emit_jmp_rel8_back(X86Emit *e, size_t target) {
    eb(e, 0xebu);
    ptrdiff_t distance = (ptrdiff_t)target - (ptrdiff_t)(e->len + 1);
    if (distance < -128 || distance > 127) e->overflow = 1;
    else eb(e, (uint8_t)(int8_t)distance);
}

// The counting build (shadow_emit.h): adds one to the count of `kind` found `way`, where rcx is
// free; leaves every other register and RFLAGS as they were.
static void emit_count(X86Emit *e, X86SiteKind kind, X86FoundWay way) {
#if X86_SHADOW_COUNTERS
    uint64_t counter = (uint64_t)(uintptr_t)&x86_64_site_counts[kind][way];
    eb(e, 0x48u); eb(e, 0x89u); eb(e, 0xc1u);                         // mov rcx, rax
    eb(e, 0x48u); eb(e, 0xa1u); eu64(e, counter);                     // mov rax, [counter]
    eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x40u); eb(e, 0x01u);           // lea rax, [rax + 1]
    eb(e, 0x48u); eb(e, 0xa3u); eu64(e, counter);                     // mov [counter], rax
    eb(e, 0x48u); eb(e, 0x89u); eb(e, 0xc8u);                         // mov rax, rcx
#else
    (void)e, (void)kind, (void)way;
#endif
}

// Stores the guest return address of an indirect call at [rsp + disp], where RSP is below the
// staging area (emit_indirect_jump, frames_on_stack): one 8-byte store, as emit_push_guest_ret. A
// return address that is no sign-extended imm32 goes through rcx, whose guest value waits in its
// staging slot. Returns whether it did that.
static int emit_store_guest_ret(X86Emit *e, uint64_t ret_rip, int32_t disp) {
    if ((uint64_t)(int64_t)(int32_t)ret_rip == ret_rip) {
        eb(e, 0x48u); eb(e, 0xc7u); eb(e, 0x84u); eb(e, 0x24u); // mov qword ptr [rsp + disp32], imm32
        eu32(e, (uint32_t)disp);
        eu32(e, (uint32_t)ret_rip);
        return 0;
    }
    emit_store_rsp(e, 1, stage_slot(e, STAGE_RCX));
    eb(e, 0x48u); eb(e, 0x8bu); eb(e, 0x0du); // mov rcx, qword ptr [rip + disp32], placed by emit_literals
    emit_literal_disp(e, ret_rip, -1);
    emit_store_rsp(e, 1, disp);
    return 1;
}

X86TableHash x86_table_hash = X86_TABLE_HASH_SWAP;

void x86_64_table_hash_select(int allow_crc32c) {
    unsigned eax, ebx = 0, ecx = 0, edx;
    int crc32c = allow_crc32c && __get_cpuid(1, &eax, &ebx, &ecx, &edx) && (ecx & bit_SSE4_2);
    int bmi2 = crc32c && __get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx) && (ebx & bit_BMI2);
    x86_table_hash = bmi2 ? X86_TABLE_HASH_CRC32C_18 : crc32c ? X86_TABLE_HASH_CRC32C : X86_TABLE_HASH_SWAP;
}

// An indirect branch whose lookup missed (emit_indirect_jump) goes on in the dispatcher, with its
// entry contract: rdx = state, scratch0/1 = guest rax/rdx, the guest's RSP, rax = the target.
static void emit_lookup_miss(X86Emit *e) {
    emit_load_thread_state(e, 2);
    stage_load(e, 1, STAGE_RAX);
    emit_store_mem_disp8(e, 2, X86_SCRATCH0, 1);
    stage_load(e, 1, STAGE_RDX);
    emit_store_mem_disp8(e, 2, X86_SCRATCH1, 1);
    stage_load(e, 1, STAGE_RCX);
    emit_move_rsp(e, stage_lowering(e));
    emit_jmp_abs_via_disp_tramp(e, e->indirect_tramp);
}

// Jumps to the translation of the guest RIP in rax. Entry contract, which the code before it sets
// up: RSP is stage_lowering below the guest's, rax = guest target RIP, guest rax in its staging
// slot (and guest rcx in its own when rcx_staged); every other register and RFLAGS are the
// guest's.
//
// Two lookups, inline and with instructions that leave RFLAGS alone (keys compare with `lea` and
// `jrcxz`, shadow_abi.h): first the site's cell, the header of a block the site went to; then the
// lookup table, whose address the bank holds, and whose entry leads to a block's header too.
// Either way the key in the header decides, so a block the engine evicted (its key emptied), or
// an entry the engine refills for another RIP meanwhile, is a miss and never a wrong block.
// A miss in both goes to the dispatcher (x86_64_shadow_dispatch_indirect), which translates the
// target and publishes it in the table. Neither lookup touches the thread state or the host stack.
//
// A hit in the table becomes the cell's block, so that a site whose target changes now and then
// finds the new one in its cell, while one thread runs the process's code (the bank's
// shared_cells_slot holds 0). Once several may, only a cell that holds no block takes one: it
// was never set, was emptied when its bank was reused, or its block was evicted (the key of the
// header it points to is X86_TABLE_EMPTY_KEY, as the bank's empty header's is). Threads that ran
// one site to targets of their own each wrote its cell on nearly every pass, which moved the
// cell's cache line between their CPUs every time (refactor/perf-jsc.md); the table, which only
// the engine writes, finds those targets without a store.
//
// The table has X86_TABLE_WAYS entries for each index (shadow_abi.h), which the lookup probes in
// turn; it reads them only (the engine fills them, engine/shadow/x86_64.c, publish_table_slot).
//
// Layout: the cell's probe, the ways', filling the cell and the code both hits share follow one
// another, so that a hit in either takes no jump but its `jrcxz`; the miss is last, a `jmp rel32`
// away (it goes on to the dispatcher anyway). The cell's `jrcxz` reaches over both ways and the
// filling, 121 bytes; the counting build counts on a way of its own.
// Way `way` of the table's entry for the target in rax: rdx = the header it leads to, rcx = 0 when
// its key is the target's.
static size_t emit_table_probe(X86Emit *e, unsigned way) {
    if (x86_table_hash == X86_TABLE_HASH_CRC32C_18) {
        eb(e, 0xb9u); eu32(e, X86_TABLE_CRC32C_SEED);          // mov ecx, seed
        eb(e, 0xf2u); eb(e, 0x0fu); eb(e, 0x38u); eb(e, 0xf1u); eb(e, 0xc8u); // crc32 ecx, eax
        eb(e, 0xb2u); eb(e, (uint8_t)(32 - X86_TABLE_BITS));   // mov dl, 32 - X86_TABLE_BITS
        eb(e, 0xc4u); eb(e, 0xe2u); eb(e, 0x6bu); eb(e, 0xf7u); eb(e, 0xc9u); // shrx ecx, ecx, edx (no RFLAGS)
        emit_rip_mem(e, 0x8bu, 2, e->table_slot);              // rdx = table
    } else {
        emit_rip_mem(e, 0x8bu, 2, e->table_slot);              // rdx = table
        if (x86_table_hash == X86_TABLE_HASH_CRC32C) {
            eb(e, 0xb9u); eu32(e, X86_TABLE_CRC32C_SEED);      // mov ecx, seed
            eb(e, 0xf2u); eb(e, 0x0fu); eb(e, 0x38u); eb(e, 0xf1u); eb(e, 0xc8u); // crc32 ecx, eax
        } else {
            eb(e, 0x89u); eb(e, 0xc1u);                        // mov ecx, eax
            eb(e, 0x0fu); eb(e, 0xc9u);                        // bswap ecx
            eb(e, 0x0fu); eb(e, 0xb7u); eb(e, 0xc9u);          // movzx ecx, cx
            eb(e, 0x8du); eb(e, 0x0cu); eb(e, 0x01u);          // lea ecx, [rcx + rax]
        }
        eb(e, 0x0fu); eb(e, 0xb7u); eb(e, 0xc9u);              // movzx ecx, cx: 16-bit index
    }
    _Static_assert(X86_TABLE_WAYS == 2, "an index's ways are 16 bytes");
    eb(e, 0x8du); eb(e, 0x0cu); eb(e, 0x09u);          // lea ecx, [rcx + rcx]
    eb(e, 0x48u); eb(e, 0x8bu); eb(e, 0x4cu); eb(e, 0xcau); eb(e, (uint8_t)(X86_TABLE_ENTRIES + 8 * way)); // mov rcx, [rdx + rcx * 8 + 16 + 8 * way]
    eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x14u); eb(e, 0x0au); // lea rdx, [rdx + rcx]: its header
    eb(e, 0x48u); eb(e, 0x8bu); eb(e, 0x0au);          // mov rcx, [rdx]: its key
    eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x0cu); eb(e, 0x01u); // lea rcx, [rcx + rax]
    return emit_jrcxz(e);
}

static void emit_indirect_jump(X86Emit *e, int rcx_staged, X86SiteKind kind) {
    _Static_assert(X86_TABLE_EMPTY_KEY > 0 && X86_TABLE_EMPTY_KEY <= 128, "the key's negation is a disp8");
    if (e->cell_count == X86_MAX_BLOCK_CELLS) {
        e->overflow = 1;
        return;
    }
    uintptr_t cell = e->cell_top - 8 * ++e->cell_count;
    if (!rcx_staged) stage_store(e, 1, STAGE_RCX);
    stage_store(e, 2, STAGE_RDX);
    emit_rip_mem(e, 0x8bu, 2, cell);                   // rdx = the cell's block header
    eb(e, 0x48u); eb(e, 0x8bu); eb(e, 0x0au);          // mov rcx, [rdx]: its key
    eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x0cu); eb(e, 0x01u); // lea rcx, [rcx + rax]: 0 on a match
    size_t cell_hit = emit_jrcxz(e);

    // The counting build counts a cell's hit on a way of its own, out of the way of the probes.
    size_t cell_counted = 0;
    if (X86_SHADOW_COUNTERS) {
        eb(e, 0xebu);
        size_t probes = e->len;
        eb(e, 0);
        patch_rel8(e, cell_hit);
        emit_count(e, kind, X86_FOUND_CELL);
        eb(e, 0xe9u);
        cell_counted = e->len;
        eu32(e, 0);
        patch_rel8(e, probes);
    }

    size_t way_hit[X86_TABLE_WAYS];
    for (unsigned way = 0; way < X86_TABLE_WAYS; ++way) way_hit[way] = emit_table_probe(e, way);
    eb(e, 0xe9u);                                      // jmp miss
    size_t miss_jump = e->len;
    eu32(e, 0);

    // Hit: rdx = the block's header. Placed before table_hit_fill so cell_hit's jrcxz only spans
    // the table probes (~95 bytes, well within rel8) and table_hit_fill jumps back here.
    size_t hit_label = e->len;
    if (X86_SHADOW_COUNTERS) {
        int32_t rel = (int32_t)(hit_label - (cell_counted + 4));
        if (!e->overflow) memcpy(e->buf + cell_counted, &rel, 4);
    } else {
        patch_rel8(e, cell_hit);
    }
    eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x52u); eb(e, X86_BLOCK_HEADER_BYTES); // lea rdx, [rdx + 16]
    stage_store(e, 2, STAGE_TARGET);
    stage_load(e, 0, STAGE_RAX);
    stage_load(e, 1, STAGE_RCX);
    stage_load(e, 2, STAGE_RDX);
    emit_staging_jump(e);

    // Table hit, rax and rcx free: the cell takes the block while one thread runs, or when it
    // holds none (the key of its header is empty; both are in the cache, the cell's lookup read
    // them). One 8-byte store, so other threads see the old header or the new one.
    for (unsigned way = 0; way < X86_TABLE_WAYS; ++way) patch_rel8(e, way_hit[way]);
    emit_count(e, kind, X86_FOUND_TABLE);
    emit_rip_mem(e, 0x8bu, 1, e->shared_cells_slot);  // rcx = 0 while one thread runs
    size_t alone = emit_jrcxz(e);
    emit_rip_mem(e, 0x8bu, 0, cell);                   // rax = the cell's block header
    eb(e, 0x48u); eb(e, 0x8bu); eb(e, 0x08u);          // mov rcx, [rax]: its key
    eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x49u); eb(e, (uint8_t)-X86_TABLE_EMPTY_KEY); // lea rcx, [rcx - empty]
    size_t empty = emit_jrcxz(e);
    emit_jmp_rel8_back(e, hit_label);
    patch_rel8(e, alone);
    patch_rel8(e, empty);
    emit_rip_mem(e, 0x89u, 2, cell);
    emit_jmp_rel8_back(e, hit_label);

    int32_t rel = (int32_t)(e->len - (miss_jump + 4));
    if (!e->overflow) memcpy(e->buf + miss_jump, &rel, 4);
    emit_count(e, kind, X86_FOUND_MISS);
    emit_lookup_miss(e);
}

// NOPs that put the 4 bytes `ahead` bytes on at a 4-byte boundary.
static void emit_align_ahead(X86Emit *e, size_t ahead) {
    static const unsigned char nops[3][3] = {{0x90}, {0x66, 0x90}, {0x0f, 0x1f, 0x00}};
    size_t pad = (4 - (e->shadow_base + e->len + ahead) % 4) % 4;
    if (pad) ebytes(e, nops[pad - 1], pad);
}

// The first target an indirect branch site takes, compared inline and reached with a direct
// `jmp rel32` the engine links (refactor/perf-shadow.md, step 9), before the lookup of
// emit_indirect_jump, which every other target goes on to. Entry contract: rcx = the guest
// target RIP, guest rcx in its staging slot, RSP stage_lowering below the guest's; every other
// register and RFLAGS are the guest's. The compare has two forms (x86_64_inline_compare). A
// block whose guest code lies below 2 GiB (a program linked at a fixed low address, whose targets
// are nearly all its own) compares with a disp32 D in the `lea`, as the step introduced it:
//
//       lea rcx, [rcx + D]    D: the negated first target, once learned (disp32, 4-byte boundary)
//       jrcxz hit
//       nop
//   A:  ...                   as below
//
// A target above 2 GiB has no disp32 to compare with, and such a site's compare is skipped once it
// takes one. Any other block (a PIE's, a shared library's, a JIT's) compares with an 8-byte D,
// from a 4-byte boundary that the NOPs before it set, X86_INLINE_WIDE_BACK bytes before A:
//
//   S:  mov [stage rax], rax  (8 bytes)
//       mov rax, [rip + D]    D: an 8-byte literal, the negated first target once learned
//       lea rcx, [rcx + rax]
//       mov rax, [stage rax]  (8 bytes)
//       jrcxz hit
//       nop (2 bytes)
//   A:  jmp learn             the site's stub (emit_learn_stub); once skipped, jmp lookup
//   hit:
//       mov rcx, [stage]      guest rcx back (and RSP, where lowered)
//   B:  jmp hit_stub          once learned, jmp <the first target's block>
//   lookup:
//
// There D is a literal (refactor/perf-jsc.md): a target anywhere compares, for two more accesses
// to the stack, which the narrow form saves where it serves. Each D lies at a boundary of its size
// and the rel32s of A and B at 4-byte ones, so that the
// engine rewrites each with one store while other threads run the code (engine/shadow/x86_64.c,
// learn_site, as set_rel32 does a direct exit's): a thread sees each whole, old or new. D starts as
// X86_INLINE_UNLEARNED, which matches no address user code can run, so no thread gets to B before
// the engine sets D, and B leads to its stub (emit_hit_stub) until the engine links it, after D.
// The engine sets D once and never again: a thread may be anywhere between the compare and B for
// as long as it likes, so B only ever leads to a translation of that target, or back to its stub
// when the link is undone (DirectPatch). Where RSP is not lowered (stage_lowering 0) and the
// engine diverts no threads, the block has no hit stub and B leads to the lookup instead, which
// finds the target and the registers there as it wants them.
//
// A takes the other targets to the stub too, so that the engine counts them: a site that takes
// others SHADOW_INLINE_MISSES times (or whose first target cannot be linked) has its compare skipped,
// a `jmp rel8` over it to the lookup in its first two bytes (x86_64_inline_skip), and A leads to
// the lookup, for a thread that was past the jump already. A site of many targets then costs a
// jump more than the lookup alone, not a compare and a branch the host mispredicts.
static void emit_inline_compare(X86Emit *e, X86SiteKind kind) {
    size_t hit;
    if (e->inline_site.narrow) {
        emit_align_ahead(e, 3);
        eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x89u); // lea rcx, [rcx + D]
        eu32(e, (uint32_t)X86_INLINE_UNLEARNED_NARROW);
        hit = emit_jrcxz(e);
        eb(e, 0x90u);
    } else {
        while ((e->shadow_base + e->len) % 4) eb(e, 0x90u);
        size_t start = e->len;
        int32_t rax_slot = stage_slot(e, STAGE_RAX);
        eb(e, 0x48u); eb(e, 0x89u); eb(e, 0x84u); eb(e, 0x24u); eu32(e, (uint32_t)rax_slot); // mov [rsp + slot], rax
        eb(e, 0x48u); eb(e, 0x8bu); eb(e, 0x05u);                                           // mov rax, [rip + D]
        e->inline_site.target_literal = emit_literal_disp(e, (uint64_t)X86_INLINE_UNLEARNED, -1);
        eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x0cu); eb(e, 0x01u);                             // lea rcx, [rcx + rax]
        eb(e, 0x48u); eb(e, 0x8bu); eb(e, 0x84u); eb(e, 0x24u); eu32(e, (uint32_t)rax_slot); // mov rax, [rsp + slot]
        hit = emit_jrcxz(e);
        eb(e, 0x66u); eb(e, 0x90u);
        if (e->len - start != X86_INLINE_WIDE_BACK) e->overflow = 1; // cannot happen: fixed encodings
    }
    e->inline_site.learn_jump = e->len;
    eb(e, 0xe9u);
    eu32(e, 0); // emit_learn_stub points it to the stub
    patch_rel8(e, hit);
    emit_count(e, kind, X86_FOUND_INLINE);
    emit_load_rsp(e, 1, stage_slot(e, STAGE_RCX));
    emit_move_rsp(e, stage_lowering(e));
    emit_align_ahead(e, 1);
    e->inline_site.link_jump = e->len;
    eb(e, 0xe9u);
    eu32(e, 0); // to the lookup, right after it, or to the hit stub (emit_hit_stub)
    e->has_inline_site = 1;
}

// After emit_inline_compare, the lookup of the site's other targets: rax = the target again, from
// `target_disp` (its place from RSP), and guest rax in its slot, as emit_indirect_jump wants them.
static void emit_inline_lookup(X86Emit *e, int32_t target_disp, X86SiteKind kind) {
    e->inline_site.target_disp = target_disp;
    emit_store_rsp(e, 0, stage_slot(e, STAGE_RAX));
    emit_load_rsp(e, 0, target_disp);
    emit_indirect_jump(e, 1, kind);
}

// The stub of an inline target site, which A leads to until the engine skips the site's compare:
// hands the target RIP to the engine (x86_64_shadow_learn_trampoline) as a direct exit does, with
// the addresses of A and B in scratch3 and the thread state's first stage slot. The engine learns
// the first target (links B and sets D), or counts a miss in the 4-byte word right before the stub,
// which no code runs (engine/shadow/x86_64.c, learn_site).
static void emit_learn_stub(X86Emit *e) {
    while ((e->shadow_base + e->len) % 4) eb(e, 0xccu);
    eu32(e, 0); // the misses
    int32_t rel = (int32_t)((int64_t)e->len - (int64_t)(e->inline_site.learn_jump + 5));
    if (!e->overflow) memcpy(e->buf + e->inline_site.learn_jump + 1, &rel, 4);
    emit_store_rsp(e, 0, stage_slot(e, STAGE_RAX));
    emit_store_rsp(e, 2, stage_slot(e, STAGE_RDX));
    emit_load_thread_state(e, 2);
    emit_load_rsp(e, 1, stage_slot(e, STAGE_RAX));
    emit_store_mem_disp8(e, 2, X86_SCRATCH0, 1);
    emit_load_rsp(e, 1, stage_slot(e, STAGE_RDX));
    emit_store_mem_disp8(e, 2, X86_SCRATCH1, 1);
    emit_code_address(e, 1, e->shadow_base + e->inline_site.learn_jump);
    emit_store_mem_disp8(e, 2, X86_SCRATCH3, 1);
    emit_code_address(e, 1, e->shadow_base + e->inline_site.link_jump);
    emit_mem_disp32(e, 0x89u, 1, 2, X86_STAGE);
    emit_load_rsp(e, 0, e->inline_site.target_disp);
    emit_load_rsp(e, 1, stage_slot(e, STAGE_RCX));
    emit_move_rsp(e, stage_lowering(e));
    emit_jmp_abs_via_disp_tramp(e, e->learn_tramp);
}

// The narrow form ends `jrcxz hit; nop` before A, the wide one `jrcxz hit; nop; nop`: the byte two
// before A is the narrow jrcxz's rel8 (6: past the nop and A) or the wide's first nop (0x66).
X86InlineCompare x86_64_inline_compare(uintptr_t learn_jump) {
    if (*(const unsigned char *)(learn_jump - 2) != 0x66u)
        return (X86InlineCompare){.word = learn_jump - X86_INLINE_NARROW_D_BACK - 4,
                                  .d = learn_jump - X86_INLINE_NARROW_D_BACK};
    uintptr_t word = learn_jump - X86_INLINE_WIDE_BACK, load = word + 8; // mov rax, [rip + disp32]
    int32_t disp;
    memcpy(&disp, (const void *)(load + 3), 4);
    return (X86InlineCompare){.word = word, .d = load + 7 + (uintptr_t)(intptr_t)disp, .wide = 1};
}

int x86_64_inline_skip(uintptr_t learn_jump, uintptr_t link_jump, uintptr_t *word, int32_t *value) {
    X86InlineCompare c = x86_64_inline_compare(learn_jump);
    // The compare starts at the word's second byte (narrow: `lea`, after the NOP that aligns its
    // disp32) or at its first (wide: `mov`); a `jmp rel8` replaces its first two bytes.
    static const unsigned char starts[2][3] = {{0x48u, 0x8du, 0x89u}, {0x48u, 0x89u, 0x84u}};
    size_t first = c.wide ? 0 : 1;
    int64_t rel = (int64_t)(link_jump + 5) - (int64_t)(c.word + first + 2);
    unsigned char bytes[4];
    memcpy(bytes, (const void *)c.word, 4);
    if (rel > 127 || memcmp(bytes + first, starts[c.wide], 3)) return 0;
    bytes[first] = 0xebu;
    bytes[first + 1] = (unsigned char)rel;
    *word = c.word;
    memcpy(value, bytes, 4);
    return 1;
}

static void emit_exit_handover(X86Emit *e);

// The other stub of an inline target site, where B leads while it is not linked: B's way to the
// first target, the one the compare's D names, with every guest register as B finds them, to the
// engine as the learn stub goes, which then links B (learn_site). rax = -D: not and lea, which
// leave RFLAGS. A block has it where RSP is lowered (stage_lowering), since B's threads have it
// back up and the lookup expects it lowered, and where the engine diverts threads out of the block
// (engine/shadow/x86_64.c, divert_locked); elsewhere B leads to the lookup.
static void emit_hit_stub(X86Emit *e) {
    e->inline_site.hit_stub = e->len;
    int32_t rel = (int32_t)((int64_t)e->len - (int64_t)(e->inline_site.link_jump + 5));
    if (!e->overflow) memcpy(e->buf + e->inline_site.link_jump + 1, &rel, 4);
    emit_exit_handover(e);
    emit_code_address(e, 0, e->shadow_base + e->inline_site.learn_jump);
    emit_store_mem_disp8(e, 2, X86_SCRATCH3, 0);
    emit_code_address(e, 0, e->shadow_base + e->inline_site.link_jump);
    emit_mem_disp32(e, 0x89u, 0, 2, X86_STAGE);
    if (e->inline_site.narrow) {
        emit_rip_mem(e, 0x63u, 0, e->shadow_base + e->inline_site.learn_jump - X86_INLINE_NARROW_D_BACK); // movsxd rax, D
    } else {
        eb(e, 0x48u); eb(e, 0x8bu); eb(e, 0x05u);          // mov rax, [rip + D]
        emit_literal_disp(e, 0, e->inline_site.target_literal);
    }
    eb(e, 0x48u); eb(e, 0xf7u); eb(e, 0xd0u);             // not rax
    eb(e, 0x48u); eb(e, 0x8du); eb(e, 0x40u); eb(e, 0x01u); // lea rax, [rax + 1]
    emit_jmp_abs_via_disp_tramp(e, e->learn_tramp);
}

// Emit direct branch to `target_guest_rip`:
// For immutable blocks, emits a 5-byte `jmp rel32` (initially jumping to an inline/trailing cold stub
// that calls `direct_tramp` to patch the 5-byte `jmp` in place!).
// For mutable blocks, routes directly through `indirect_tramp`!
typedef struct {
    size_t rel_pos; // where the rel32 of its `jmp` or `jcc` lies
    uint64_t target_rip;
} DirectExit;

// Emit: the `jmp rel32` of a direct exit, which goes to its stub for now. The engine rewrites the
// rel32 of an immutable block's exit while other threads may be running it (link_block, and
// invalidation undoing the link): a CPU fetching it at that moment must see the old or the new
// rel32, never half of each, or it jumps anywhere. x86 promises nothing for a store across a
// 4-byte boundary (a cache line may split it), so NOPs come first and the rel32 is aligned, which
// the engine's one 4-byte store then changes whole (engine/shadow/x86_64.c, set_rel32). The exits
// of a mutable block are never rewritten and take no padding.
static DirectExit emit_exit_jmp(X86Emit *e, uint64_t target_rip) {
    if (e->immutable) {
        static const unsigned char nops[3][3] = {{0x90}, {0x66, 0x90}, {0x0f, 0x1f, 0x00}};
        size_t pad = (size_t)(3 - (e->shadow_base + e->len) % 4);
        if (pad) ebytes(e, nops[pad - 1], pad);
    }
    eb(e, 0xe9u);
    DirectExit exit = {.rel_pos = e->len, .target_rip = target_rip};
    eu32(e, 0);
    return exit;
}

// Emit: `jcc rel32` to a direct exit's stub, for a conditional branch the block goes on after
// (its fallthrough), as emit_exit_jmp emits a `jmp`: the engine links it in the same way, and its
// rel32 is aligned for the same reason.
static DirectExit emit_exit_jcc(X86Emit *e, uint8_t cc, uint64_t target_rip) {
    if (e->immutable) {
        static const unsigned char nops[3][3] = {{0x90}, {0x66, 0x90}, {0x0f, 0x1f, 0x00}};
        size_t pad = (size_t)(2 - (e->shadow_base + e->len) % 4 + 4) % 4;
        if (pad) ebytes(e, nops[pad - 1], pad);
    }
    eb(e, 0x0fu);
    eb(e, (uint8_t)(0x80u | cc));
    DirectExit exit = {.rel_pos = e->len, .target_rip = target_rip};
    eu32(e, 0);
    return exit;
}

static void emit_indirect_exit_const(X86Emit *e, uint64_t target_rip) {
    emit_move_rsp(e, -stage_lowering(e));
    stage_store(e, 0, STAGE_RAX);
    emit_movabs(e, 0, target_rip);
    emit_indirect_jump(e, 0, X86_SITE_EXIT);
}

// Hands rax and rdx to the engine's trampoline (emit_learn_stub, emit_hit_stub): rdx = the
// thread state, scratch0/1 = guest rax/rdx. Guest rdx waits below the red zone meanwhile, above
// RSP where the host builds exception frames there (as in emit_indirect_jump).
static void emit_exit_handover(X86Emit *e) {
    if (e->compat) { // guest rdx waits in r9
        emit_mov_rr(e, 9, 2);
        emit_load_thread_state(e, 2);
        emit_store_mem_disp8(e, 2, X86_SCRATCH0, 0);
        emit_store_mem_disp8(e, 2, X86_SCRATCH1, 9);
        return;
    }
    int32_t lowering = e->frames_on_stack ? 136 : 0;
    emit_move_rsp(e, -lowering);
    emit_store_rsp(e, 2, lowering - 136);
    emit_load_thread_state(e, 2);
    emit_store_mem_disp8(e, 2, X86_SCRATCH0, 0);
    emit_load_rsp(e, 0, lowering - 136);
    emit_store_mem_disp8(e, 2, X86_SCRATCH1, 0);
    emit_move_rsp(e, lowering);
}

// The code of a way out to the engine that hands the guest's registers over, the same for every
// one (refactor/perf-jsc.md, "出口桩"): RSP past the guest's red zone (`lea`, which leaves RFLAGS
// alone), then a `call` to `tramp`, a stub of the bank that jumps to the trampoline, whose return
// address is where the way's data follows (what the caller emits next). The trampoline reads the
// data and goes on from the guest's RSP, never returning: the stub is 10 bytes and its data, where
// each way out took about 60 bytes of code of its own. Returns where the data starts.
static size_t emit_handover_stub(X86Emit *e, uintptr_t tramp) {
    static const unsigned char lower[] = {0x48, 0x8d, 0x64, 0x24, 0x80}; // lea rsp, [rsp - 128]
    ebytes(e, lower, sizeof lower);
    int64_t rel = (int64_t)tramp - (int64_t)(e->shadow_base + e->len + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) e->overflow = 1; // cannot happen: the stub is in the bank
    eb(e, 0xe8u);
    eu32(e, (uint32_t)(int32_t)rel);
    return e->len;
}

// At a block entry the guest's registers are complete. Poll without changing RFLAGS or writing
// within the red zone. On a request the dispatcher resumes at this RIP and takes the safe point
// on its own stack before reentering the block.
static void emit_safe_point_poll(X86Emit *e, uint64_t guest_rip) {
    enum { RCX_SPILL = 136 };
    if (e->compat) { // guest rcx waits in r10
        emit_mov_rr(e, 10, 1);
        emit_load_thread_state(e, 1);
        eb(e, 0x8bu); eb(e, 0x89u); eu32(e, X86_SAFE_POINT); // mov ecx, [rcx + X86_SAFE_POINT]
        size_t clear = emit_jrcxz(e);
        emit_mov_rr(e, 1, 10);
        emit_exit_handover(e);
        emit_movabs(e, 0, guest_rip);
        emit_jmp_abs_via_disp_tramp(e, e->indirect_tramp);
        patch_rel8(e, clear);
        emit_mov_rr(e, 1, 10);
        return;
    }
    emit_move_rsp(e, -RCX_SPILL);
    emit_store_rsp(e, 1, 0);
    emit_load_thread_state(e, 1);
    eb(e, 0x8bu); eb(e, 0x89u); eu32(e, X86_SAFE_POINT); // mov ecx, [rcx + X86_SAFE_POINT]
    size_t clear = emit_jrcxz(e);
    emit_load_rsp(e, 1, 0);
    emit_move_rsp(e, RCX_SPILL);
    emit_exit_handover(e);
    emit_movabs(e, 0, guest_rip);
    emit_jmp_abs_via_disp_tramp(e, e->indirect_tramp);
    patch_rel8(e, clear);
    emit_load_rsp(e, 1, 0);
    emit_move_rsp(e, RCX_SPILL);
}

static void emit_trap_exit(X86Emit *e, uint64_t guest_rip, uint64_t info);

// The check of a block that checks its source (X86TranslateRequest.check_source), after the rest of
// its code: the block's entry jumps here (its `jmp rel32` at `entry`), and here back to after that
// jump when the guest's `size` bytes at `address` are still `bytes`. Leaves every guest register
// and RFLAGS as they were. 64-bit code's RCX, RAX and RDX wait below its red zone
// (X86_CHECK_SPILL); 32-bit code, which has no red zone, keeps its stack, and its RCX waits in r11,
// r8 and r10 taking RAX's and RDX's parts (the translation's registers there). Each 8 bytes (the
// last 8 may overlap the ones before) are loaded into RCX and the expected value, negated in a table
// after the check, added with `lea` (into RDX first), which JRCXZ tests; fewer than 8 bytes, 4 at a
// time, the expected value in the `lea` itself, and fewer than 4, one at a time. Returns where it
// reads the guest's bytes (X86TranslateResult.check_offset, .check_end).
static void emit_check_registers(X86Emit *e, int save) {
    if (e->compat) {
        if (save) emit_mov_rr(e, 11, 1);
        else emit_mov_rr(e, 1, 11);
        return;
    }
    if (save) {
        emit_move_rsp(e, -X86_CHECK_SPILL);
        emit_store_rsp(e, 1, 0);
        emit_store_rsp(e, 0, 8);
        emit_store_rsp(e, 2, 16);
    } else {
        emit_load_rsp(e, 1, 0);
        emit_load_rsp(e, 0, 8);
        emit_load_rsp(e, 2, 16);
        emit_move_rsp(e, X86_CHECK_SPILL);
    }
}
static void emit_source_check(X86Emit *e, size_t entry, uint64_t address, const unsigned char *bytes, size_t size,
                              size_t *check_offset, size_t *check_end) {
    int32_t rel = (int32_t)(e->len - (entry + 5));
    memcpy(e->buf + entry + 1, &rel, 4);
    emit_check_registers(e, 1);
    // The source's address in rax (r8 for 32-bit code), the expected value in rdx (r10: REX.R, REX.X).
    unsigned base_rex = e->compat ? 0x01u : 0, value_rex = e->compat ? 0x04u : 0;
    emit_movabs(e, e->compat ? 8 : 0, address);
    // A chunked window's bytes are at their host address: rax takes it, rcx the delta.
    if (x86_window_by_delta(e)) x86_window_to_host(e, 0, 1);
    *check_offset = e->len;
    enum { MOST = X86_CHECK_MAX_GUEST_BYTES / 4 + 4 };
    size_t stale[MOST], stale_count = 0;
    struct { size_t disp_pos; uint64_t negated; } table[MOST];
    size_t table_count = 0;
    size_t step = size >= 8 ? 8 : size >= 4 ? 4 : 1;
    for (size_t at = 0; at < size && stale_count < MOST; at += step) {
        size_t from = at + step > size ? size - step : at;
        // mov rcx, qword [rax + disp] / mov ecx, dword [rax + disp] / movzx ecx, byte [rax + disp]
        if (e->window == X86_WINDOW_LINEAR) eb(e, 0x65u); // the guest's bytes, at their guest address
        if (step == 8) {
            eb(e, (uint8_t)(0x48u | base_rex)); eb(e, 0x8bu);
        } else if (step == 4) {
            if (base_rex) eb(e, (uint8_t)(0x40u | base_rex));
            eb(e, 0x8bu);
        } else {
            if (base_rex) eb(e, (uint8_t)(0x40u | base_rex));
            eb(e, 0x0fu); eb(e, 0xb6u);
        }
        if (from < 128) {
            eb(e, 0x48u);
            eb(e, (uint8_t)from);
        } else {
            eb(e, 0x88u);
            eu32(e, (uint32_t)from);
        }
        if (step == 8) {
            uint64_t expected;
            memcpy(&expected, bytes + from, 8);
            eb(e, (uint8_t)(0x48u | value_rex)); eb(e, 0x8bu); eb(e, 0x15u); // mov rdx, [rip + disp32]: the table's
            table[table_count].disp_pos = e->len;
            table[table_count++].negated = 0 - expected;
            eu32(e, 0);
            eb(e, (uint8_t)(0x48u | value_rex >> 1)); eb(e, 0x8du); eb(e, 0x0cu); eb(e, 0x11u); // lea rcx, [rcx + rdx]
        } else {
            uint32_t expected = 0;
            memcpy(&expected, bytes + from, step);
            eb(e, 0x8du); eb(e, 0x89u); eu32(e, 0u - expected); // lea ecx, [rcx - expected]
        }
        eb(e, 0xe3u); eb(e, 5);                                 // jrcxz past the jmp
        eb(e, 0xe9u); eu32(e, 0);                               // jmp to `stale`, placed below
        stale[stale_count++] = e->len - 4;
    }
    *check_end = e->len;
    emit_check_registers(e, 0);
    eb(e, 0xe9u);
    eu32(e, (uint32_t)(int32_t)((int64_t)(entry + 5) - (int64_t)(e->len + 4)));
    for (size_t i = 0; i < stale_count && !e->overflow; ++i) {
        rel = (int32_t)(e->len - (stale[i] + 4));
        memcpy(e->buf + stale[i], &rel, 4);
    }
    emit_check_registers(e, 0);
    emit_trap_exit(e, address, x86_trap_info(X86_TRAP_STALE, 0, 0, 0)); // the guest's code is dropped by address
    if (!table_count) return;
    while ((e->shadow_base + e->len) % 8) eb(e, 0xccu);
    for (size_t i = 0; i < table_count; ++i) {
        int32_t disp = (int32_t)(e->len - (table[i].disp_pos + 4));
        if (!e->overflow) memcpy(e->buf + table[i].disp_pos, &disp, 4);
        eu64(e, table[i].negated);
    }
}

// 32-bit code has no red zone: nothing may be written below its ESP, where natively nothing but the
// program writes (and a signal frame, only on that stack). So its direct and trap exits do not
// call through a stub as emit_handover_stub does, which would leave the return address and the
// guest's rax and rdx below ESP: they hand over in the thread state as the stub's trampoline would
// (emit_exit_handover; r9, which 32-bit code never names, holds the patch site or the trap's info)
// and jump to the direct or trap trampoline themselves. About 40 bytes of code an exit.
static void emit_compat_exit(X86Emit *e, uint64_t rax, uintptr_t tramp) {
    emit_store_mem_disp8(e, 2, X86_SCRATCH3, 9);
    emit_movabs(e, 0, rax);
    emit_jmp_abs_via_disp_tramp(e, tramp);
}

static void emit_direct_exit_stub(X86Emit *e, DirectExit ex) {
    // Point the exit's `jmp` or `jcc` here:
    int32_t rel = (int32_t)((int64_t)e->len - (int64_t)(ex.rel_pos + 4));
    memcpy(e->buf + ex.rel_pos, &rel, 4);

    if (!e->immutable || e->ahead_of_time) {
        emit_indirect_exit_const(e, ex.target_rip);
        return;
    }
    if (e->compat) { // the patch site, found from here
        emit_exit_handover(e);
        int32_t disp = (int32_t)((int64_t)ex.rel_pos - (int64_t)(e->len + 7));
        eb(e, 0x4cu); eb(e, 0x8du); eb(e, 0x0du); eu32(e, (uint32_t)disp); // lea r9, [rip + disp]
        emit_compat_exit(e, ex.target_rip, e->direct_tramp);
        return;
    }
    // The data: the target, then the distance of the exit's rel32 from the data.
    size_t data = emit_handover_stub(e, e->exit_tramp);
    eu64(e, ex.target_rip);
    eu32(e, (uint32_t)(int32_t)((int64_t)ex.rel_pos - (int64_t)data));
}

// Leaves the block for x86_64_shadow_handle_trap at a policed instruction, with every guest
// register intact: the same hand-over as a direct exit, with the trap's info in place of the
// patch site.
static void emit_trap_exit(X86Emit *e, uint64_t guest_rip, uint64_t info) {
    if (e->compat) {
        emit_exit_handover(e);
        emit_movabs(e, 9, info);
        emit_compat_exit(e, guest_rip, e->trap_tramp);
        return;
    }
    emit_handover_stub(e, e->trap_exit_tramp);
    eu64(e, guest_rip);
    eu64(e, info);
}






// How far a PUSH or POP with a memory operand moves RSP: a scratch register saved below RSP before
// the instruction is found that much further from RSP after it.
static int32_t rsp_change(const X86Decoded *d) {
    if (d->has_vex || d->map != 0 || !d->has_modrm) return 0;
    if (d->opcode == 0xffu && ((d->modrm >> 3) & 7u) == 6u) return -8;
    if (d->opcode == 0x8fu && ((d->modrm >> 3) & 7u) == 0u) return 8;
    return 0;
}

// Emit: lea dst, [reg + dst], which adds reg to dst without touching RFLAGS (dst is never RSP).
static void emit_lea_add(X86Emit *e, unsigned dst, unsigned reg) {
    unsigned mod = (reg & 7u) == 5 ? 1u : 0u; // rbp and r13 as a base need a displacement
    eb(e, (uint8_t)(0x48u | ((dst >> 3) << 2) | ((dst >> 3) << 1) | (reg >> 3)));
    eb(e, 0x8du);
    eb(e, (uint8_t)(mod << 6 | (dst & 7u) << 3 | 4u));
    eb(e, (uint8_t)((dst & 7u) << 3 | (reg & 7u)));
    if (mod) eb(e, 0);
}

// Re-emits an instruction that has a memory operand with `base` as the operand's base register in
// place of the one it had (none, or RIP, included), and without an fs prefix. Only the B bit
// changes in its REX, VEX, XOP or EVEX prefix, which all keep it in the same place; the index
// register with its X bit (and EVEX's V' for a vector index), the scale, and the displacement as
// encoded, which EVEX scales by the size of the operand, all stay. A RIP-relative operand becomes
// [base]: its whole address is in the register. `base` comes from pick_free_tmp, so it is r8 to
// r15 only when can_use_r8_r15. A REX byte the CPU ignored among the legacy prefixes is left out:
// right before the opcode it would count.
void x86_emit_with_base(X86Emit *e, const unsigned char *raw, const X86Decoded *d, unsigned base) {
    if (e->window == X86_WINDOW_LINEAR) eb(e, 0x65u); // the address in `base` is the guest's
    // A chunked window's `base` holds a whole host address: a 32-bit address size would cut it.
    int whole = x86_window_by_delta(e);
    for (size_t i = 0; i < d->prefix_end; ++i)
        if (raw[i] != 0x64u && raw[i] != 0x65u && !(whole && raw[i] == 0x67u) && x86_is_legacy_prefix(raw[i]))
            eb(e, raw[i]);
    const unsigned char *lead = raw + d->prefix_end;
    if (d->has_vex == 2) {
        ebytes(e, lead, 2);
    } else if (d->has_vex) {
        eb(e, lead[0]);
        eb(e, (uint8_t)((lead[1] & ~0x20u) | ((~base >> 3) & 1u) << 5));
        ebytes(e, lead + 2, d->has_vex == 4 ? 2 : 1);
    } else if (d->has_rex) {
        // Without a SIB, REX.X means nothing; with the SIB below that RSP or R12 as the base need,
        // it would name an index.
        eb(e, (uint8_t)((d->rex & ~(d->has_sib ? 1u : 3u)) | base >> 3));
    }
    ebytes(e, raw + d->opcode_pos, d->modrm_pos - d->opcode_pos);

    unsigned mod = d->modrm >> 6;
    size_t disp_size = d->disp_size;
    if (d->is_rip_rel) {
        mod = 0;
        disp_size = 0;
    } else if (mem_base(d) < 0) {
        mod = 2; // a SIB without a base: its disp32 stays, now with a base
    }
    int zero_disp8 = mod == 0 && (base & 7u) == 5;
    if (zero_disp8) mod = 1;
    if (d->has_sib) {
        eb(e, (uint8_t)(mod << 6 | (d->modrm & 0x38u) | 4u));
        eb(e, (uint8_t)((d->sib & ~7u) | (base & 7u)));
    } else if ((base & 7u) == 4) { // RSP or R12 as the base: a SIB with no index
        eb(e, (uint8_t)(mod << 6 | (d->modrm & 0x38u) | 4u));
        eb(e, 0x24u);
    } else {
        eb(e, (uint8_t)(mod << 6 | (d->modrm & 0x38u) | (base & 7u)));
    }
    if (zero_disp8) eb(e, 0);
    else ebytes(e, raw + d->disp_pos, disp_size);
    if (d->imm_size) ebytes(e, raw + d->imm_pos, d->imm_size);
}

// Whether the instruction reads or writes RSP: names it (ModRM's reg field, VEX's vvvv or the
// memory operand's base; which may also name a vector register, which only costs the slower
// way below), or pushes or pops.
// Re-emits an instruction whose memory operand has a base and no index with `index` (scale 1) as
// its index, all else as it is: a chunked window's host address is its guest address + the delta in
// `index` (x86_emit_chunked_operand). `index` is r8 to r15 only where the instruction has a REX or a
// three-byte VEX, XOP or EVEX prefix (can_use_r8_r15).
static void emit_insn_with_index(X86Emit *e, const unsigned char *raw, const X86Decoded *d, unsigned index) {
    for (size_t i = 0; i < d->prefix_end; ++i)
        if (raw[i] != 0x64u && raw[i] != 0x65u && raw[i] != 0x67u && x86_is_legacy_prefix(raw[i])) eb(e, raw[i]);
    const unsigned char *lead = raw + d->prefix_end;
    if (d->has_vex == 2) {
        ebytes(e, lead, 2);
    } else if (d->has_vex) {
        eb(e, lead[0]);
        eb(e, (uint8_t)((lead[1] & ~0x40u) | ((~index >> 3) & 1u) << 6)); // X, inverted
        ebytes(e, lead + 2, d->has_vex == 4 ? 2 : 1);
    } else if (d->has_rex) {
        eb(e, (uint8_t)(d->rex | (index >> 3) << 1));
    }
    ebytes(e, raw + d->opcode_pos, d->modrm_pos - d->opcode_pos);
    unsigned base = (unsigned)mem_base(d);
    eb(e, (uint8_t)((d->modrm & 0xf8u) | 4u)); // the same mod and reg, a SIB
    eb(e, (uint8_t)((index & 7u) << 3 | (base & 7u)));
    ebytes(e, raw + d->disp_pos, d->disp_size);
    if (d->imm_size) ebytes(e, raw + d->imm_pos, d->imm_size);
}

// Whether the instruction's memory operand has a vector index (VSIB: gathers, scatters and their
// prefetches), which LEA cannot compute.
static int has_vsib(const X86Decoded *d) {
    if (!d->has_vex || d->map != 2 || !d->has_sib) return 0;
    uint8_t op = d->opcode;
    return (op >= 0x90u && op <= 0x93u) || (op >= 0xa0u && op <= 0xa3u) || op == 0xc6u || op == 0xc7u;
}

// Emit: lea dst, the instruction's memory operand with `base` as its base (-1: none) and its index,
// scale and displacement, all of them as a SIB with a disp32. A RIP-relative operand counts as
// [base] alone. A vector index (VSIB), and EVEX's displacement, which it scales by the operand's
// size, are left out: the address is then its base's (and index's), which the window keeps in the
// same piece of the host's (arch/window.h).
static void emit_operand_lea(X86Emit *e, const unsigned char *raw, const X86Decoded *d, unsigned dst, int base) {
    unsigned index = 4, scale = 0; // none
    int32_t disp = 0;
    if (!d->is_rip_rel) {
        if (d->has_sib && !has_vsib(d)) {
            index = ((d->sib >> 3) & 7u) | ((d->ext & 2u) << 2);
            scale = d->sib >> 6;
        }
        if (d->disp_size == 4) memcpy(&disp, raw + d->disp_pos, 4);
        else if (d->disp_size == 1 && d->has_vex != 4) disp = (int8_t)raw[d->disp_pos];
    }
    unsigned b = base >= 0 ? (unsigned)base : 5u;
    if (d->has_67) eb(e, 0x67u); // the address in 32 bits, zero-extended, as the instruction's
    eb(e, (uint8_t)(0x48u | (dst >> 3) << 2 | (index >> 3) << 1 | (base >= 0 ? b >> 3 : 0u)));
    eb(e, 0x8du);
    eb(e, (uint8_t)((base >= 0 ? 0x84u : 0x04u) | (dst & 7u) << 3)); // [SIB + disp32], or [SIB] with no base
    eb(e, (uint8_t)(scale << 6 | (index & 7u) << 3 | (b & 7u)));
    eu32(e, (uint32_t)disp);
}

static int uses_rsp(const X86Decoded *d) {
    return modrm_reg(d) == 4 || (d->has_vex && d->vvvv == 4) || mem_base(d) == 4 || rsp_change(d) != 0;
}

// Scratch registers for a guest instruction whose memory operand the translation addresses itself
// (emit_fs_rewritten, emit_far_rip_rel): their guest values wait below the red zone while the
// instruction runs, and come back after it. emit_scratch_save leaves `tmp` holding the thread
// state when `want_state`; `tmp2` (-1: none) is free until emit_scratch_restore2, `tmp` until
// emit_scratch_restore. Where the host builds exception frames on the thread's stack
// (frames_on_stack; a write watch faults in the instruction), they must not wait below RSP: an
// instruction that does not use RSP runs with RSP below them (the red zone and 8 bytes per
// register), and for one that does they wait in the thread state, which costs more loads.
// 32-bit code (e->compat) has no red zone, and natively nothing but the program writes below its
// ESP: nothing waits on its stack. r8 to r15 are not its registers (the 64-bit code's wait in
// X86ThreadState.compat_high), so a scratch register among them needs no saving, and one below r8
// waits in r14 (tmp) or r15 (tmp2), which pick_free_tmp never gives.
typedef struct {
    unsigned tmp;
    int tmp2;
    int in_state;
    int32_t lowered; // how far RSP is below the guest's while the instruction runs
    int32_t below;   // how far below that RSP the values are
    int compat;      // 32-bit code: low registers wait in r14 and r15, nothing on the stack
} Scratch;

enum { SCRATCH_COMPAT_TMP = 14, SCRATCH_COMPAT_TMP2 = 15 };

static Scratch emit_scratch_save(X86Emit *e, const X86Decoded *d, unsigned tmp, int tmp2, int want_state) {
    if (e->compat) {
        Scratch s = {.tmp = tmp, .tmp2 = tmp2, .compat = 1};
        if (tmp < 8) emit_mov_rr(e, SCRATCH_COMPAT_TMP, tmp);
        if (tmp2 >= 0 && tmp2 < 8) emit_mov_rr(e, SCRATCH_COMPAT_TMP2, (unsigned)tmp2);
        if (want_state) emit_load_thread_state(e, tmp);
        return s;
    }
    int32_t bytes = 128 + 8 * (tmp2 >= 0 ? 2 : 1);
    Scratch s = {.tmp = tmp, .tmp2 = tmp2, .in_state = e->frames_on_stack && uses_rsp(d)};
    if (e->frames_on_stack && !s.in_state) s.lowered = bytes;
    else if (!e->frames_on_stack) s.below = bytes;
    emit_move_rsp(e, -(bytes - s.below));
    emit_store_rsp(e, tmp, -s.below);
    if (tmp2 >= 0) emit_store_rsp(e, (unsigned)tmp2, 8 - s.below);
    if (s.in_state || want_state) emit_load_thread_state(e, tmp);
    if (s.in_state) {
        // pop qword ptr [tmp + X86_STAGE + 8 * i]: each value from RSP into the thread state.
        for (int i = 0; i < (tmp2 >= 0 ? 2 : 1); ++i) {
            if (tmp >= 8) eb(e, 0x41u);
            eb(e, 0x8fu);
            eb(e, 0x80u | (tmp & 7u));
            eu32(e, (uint32_t)(X86_STAGE + 8 * i));
        }
        emit_move_rsp(e, 128);
    }
    return s;
}

static void emit_scratch_restore2(X86Emit *e, const Scratch *s) {
    unsigned tmp2 = (unsigned)s->tmp2;
    if (s->compat) {
        if (tmp2 < 8) emit_mov_rr(e, tmp2, SCRATCH_COMPAT_TMP2);
    } else if (s->in_state) {
        emit_load_thread_state(e, tmp2);
        emit_mem_disp32(e, 0x8bu, tmp2, tmp2, X86_STAGE + 8);
    } else {
        emit_load_rsp(e, tmp2, 8 - s->below);
    }
}

// After the instruction, which moved RSP by `rsp_moved` (a push or pop).
static void emit_scratch_restore(X86Emit *e, const Scratch *s, int32_t rsp_moved) {
    if (s->compat) {
        if (s->tmp < 8) emit_mov_rr(e, s->tmp, SCRATCH_COMPAT_TMP);
    } else if (s->in_state) {
        emit_load_thread_state(e, s->tmp);
        emit_mem_disp32(e, 0x8bu, s->tmp, s->tmp, X86_STAGE);
    } else {
        emit_load_rsp(e, s->tmp, -s->below - rsp_moved);
        emit_move_rsp(e, s->lowered);
    }
}

// The fixup of the instruction that runs between emit_scratch_save and emit_scratch_restore, once
// tmp2 is back (emit_scratch_restore2) or was never taken: only tmp is set aside.
static void emit_scratch_fixup(X86Emit *e, const Scratch *s, int with_tmp2) {
    X86FaultFixup *f = emit_fixup(e, s->lowered);
    if (s->compat) {
        if (s->tmp < 8) fixup_restore(f, s->tmp, X86_RESTORE_COPY, SCRATCH_COMPAT_TMP);
        if (with_tmp2 && s->tmp2 >= 0 && s->tmp2 < 8) fixup_restore(f, (unsigned)s->tmp2, X86_RESTORE_COPY, SCRATCH_COMPAT_TMP2);
        return;
    }
    fixup_restore(f, s->tmp, s->in_state ? X86_RESTORE_STAGE : X86_RESTORE_STACK, s->in_state ? 0 : -s->below);
    if (with_tmp2)
        fixup_restore(f, (unsigned)s->tmp2, s->in_state ? X86_RESTORE_STAGE : X86_RESTORE_STACK, s->in_state ? 1 : 8 - s->below);
}

// Whether an instruction the translation runs may change the x87's FOP, FIP or FDP: an x87
// instruction (D8 to DF; FNSTENV and FNSAVE are the engine's, x86_insn_system), or FXRSTOR. The
// control instructions but FNINIT, FLDENV and FRSTOR (FNSTCW, FNSTSW, FLDCW, FNCLEX, FENI, FDISI,
// FSETPM: x86_x87_is_control) do not, and need no note.
static int changes_x87_pointers(const X86Decoded *d) {
    if (d->has_vex) return 0;
    if (d->map == 1) return d->opcode == 0xaeu && d->has_modrm && (d->modrm >> 6) != 3 && ((d->modrm >> 3) & 7u) == 1;
    if (d->map != 0 || (d->opcode & 0xf8u) != 0xd8u || !d->has_modrm) return 0;
    unsigned op = d->opcode & 7u, reg = (d->modrm >> 3) & 7u;
    if ((d->modrm >> 6) != 3) return !(op == 1 && (reg == 5 || reg == 7)) && !(op == 5 && reg == 7);
    return !(op == 3 && d->modrm >= 0xe0u && d->modrm <= 0xe4u && d->modrm != 0xe3u) && !(op == 7 && d->modrm == 0xe0u);
}

// mov dword ptr [base + disp32], imm32
static void emit_store_imm32(X86Emit *e, unsigned base, int32_t disp, uint32_t imm) {
    if (base >= 8) eb(e, 0x41u);
    eb(e, 0xc7u);
    eb(e, (uint8_t)(0x80u | (base & 7u)));
    if ((base & 7u) == 4) eb(e, 0x24u);
    eu32(e, (uint32_t)disp);
    eu32(e, imm);
}

// mov word ptr [base + disp32], imm16
static void emit_store_imm16(X86Emit *e, unsigned base, int32_t disp, uint16_t imm) {
    eb(e, 0x66u);
    if (base >= 8) eb(e, 0x41u);
    eb(e, 0xc7u);
    eb(e, (uint8_t)(0x80u | (base & 7u)));
    if ((base & 7u) == 4) eb(e, 0x24u);
    eu32(e, (uint32_t)disp);
    eb(e, (uint8_t)imm), eb(e, (uint8_t)(imm >> 8));
}

// The segment register (ES 0, CS 1, SS 2, DS 3, FS 4, GS 5) a 32-bit or 64-bit memory operand of
// the guest's instruction `d` at `raw` goes through: the last segment override among its prefixes,
// else SS for an EBP or ESP base, else DS.
static unsigned operand_segment(const unsigned char *raw, const X86Decoded *d) {
    int segment = -1;
    for (size_t i = 0; i < d->prefix_end; ++i) {
        static const int8_t of[8] = {0, 1, 2, 3, -1, -1, -1, -1};
        uint8_t b = raw[i];
        if (b == 0x26u || b == 0x2eu || b == 0x36u || b == 0x3eu) segment = of[(b >> 3) & 3u];
        else if (b == 0x64u || b == 0x65u) segment = 4 + (b & 1u);
    }
    if (segment >= 0) return (unsigned)segment;
    unsigned mod = d->modrm >> 6, base = d->has_sib ? d->sib & 7u : d->modrm & 7u;
    if (base == 4 && d->has_sib) return 2;           // ESP
    if (base == 5 && mod != 0 && !d->is_rip_rel) return 2; // EBP (mod 00 has no base)
    return 3;
}

// mov byte ptr [base + disp32], imm8
static void emit_store_imm8(X86Emit *e, unsigned base, int32_t disp, uint8_t imm) {
    if (base >= 8) eb(e, 0x41u);
    eb(e, 0xc6u);
    eb(e, (uint8_t)(0x80u | (base & 7u)));
    if ((base & 7u) == 4) eb(e, 0x24u);
    eu32(e, (uint32_t)disp);
    eb(e, imm);
}

// A guest of AMD's (X86TranslateRequest.vendor_amd), after an x87 instruction (changes_x87_pointers)
// at `guest_rip` whose guest encoding is `guest` (its opcode and ModRM make FOP; `d` and `raw` are
// the instruction as translated): the pointers it leaves, the guest's, go into the thread state's
// x87_note (shadow_abi.h, X86_X87_NOTE_*), where a host signal's frame finds them
// (x86_resume_x87_pointers), since an AMD host's kernel saves none while FSW.ES is clear and
// sigreturn loads the frame's. FIP and FOP are constants; FDP, of a memory operand, its address
// (LEA of the operand: x87 instructions change no general register), and its segment register
// (operand_segment, as the guest encodes it: FDS). FNINIT's are 0. FLDENV,
// FRSTOR and FXRSTOR load theirs from memory: FNSTENV reads them back from the CPU (FLDCW then
// restores the control word it masked, and nothing it unmasks is pending at the time), which
// costs more, for instructions that are rare. Nothing here changes RFLAGS; the scratch registers
// wait as emit_scratch_save keeps them. The rest of a guest's x87 instructions cost a few moves.
static void emit_x87_note(X86Emit *e, const unsigned char *raw, const X86Decoded *d, const unsigned char *guest_raw,
                          const X86Decoded *guest, uint64_t guest_rip, uint64_t guest_next) {
    uint32_t avoid = named_gprs(d);
    unsigned tmp = pick_free_tmp(avoid, 1);
    unsigned tmp2 = pick_free_tmp(avoid | 1u << tmp, 1);
    int mem = (d->modrm >> 6) != 3;
    int loads = d->map == 1 || (mem && ((d->opcode & 7u) == 1 || (d->opcode & 7u) == 5) && ((d->modrm >> 3) & 7u) == 4);
    int fninit = d->map == 0 && d->opcode == 0xdbu && d->modrm == 0xe3u;
    Scratch s = emit_scratch_save(e, d, tmp, (int)tmp2, 0);
    // The operand's address first, while the guest's registers are all there.
    if (mem && !loads && !d->is_rip_rel) emit_operand_lea(e, raw, d, tmp2, mem_base(d));
    emit_load_thread_state(e, tmp);
    int32_t note = X86_X87_NOTE;
    if (loads) {
        int32_t env = X86_X87_ENV;
        if (tmp >= 8) eb(e, 0x41u);
        eb(e, 0xd9u), eb(e, (uint8_t)(0xb0u | (tmp & 7u))), eu32(e, (uint32_t)env); // fnstenv [tmp + env]
        if (tmp >= 8) eb(e, 0x41u);
        eb(e, 0xd9u), eb(e, (uint8_t)(0xa8u | (tmp & 7u))), eu32(e, (uint32_t)env); // fldcw [tmp + env]
        // mov tmp2d, [tmp + env + 12] (zero-extends); mov [tmp + note + FIP], tmp2
        eb(e, (uint8_t)(0x40u | ((tmp2 >> 3) << 2) | (tmp >> 3))), eb(e, 0x8bu);
        eb(e, (uint8_t)(0x80u | (tmp2 & 7u) << 3 | (tmp & 7u))), eu32(e, (uint32_t)(env + 12));
        emit_mem_disp32(e, 0x89u, tmp2, tmp, note + X86_X87_NOTE_FIP);
        eb(e, (uint8_t)(0x40u | ((tmp2 >> 3) << 2) | (tmp >> 3))), eb(e, 0x8bu);
        eb(e, (uint8_t)(0x80u | (tmp2 & 7u) << 3 | (tmp & 7u))), eu32(e, (uint32_t)(env + 20));
        emit_mem_disp32(e, 0x89u, tmp2, tmp, note + X86_X87_NOTE_FDP);
        // movzx tmp2d, word [tmp + env + 18] (FOP: the bits above it are 0); mov [tmp + note + FOP], tmp2w
        eb(e, (uint8_t)(0x40u | ((tmp2 >> 3) << 2) | (tmp >> 3))), eb(e, 0x0fu), eb(e, 0xb7u);
        eb(e, (uint8_t)(0x80u | (tmp2 & 7u) << 3 | (tmp & 7u))), eu32(e, (uint32_t)(env + 18));
        eb(e, 0x66u), eb(e, (uint8_t)(0x40u | ((tmp2 >> 3) << 2) | (tmp >> 3))), eb(e, 0x89u);
        eb(e, (uint8_t)(0x80u | (tmp2 & 7u) << 3 | (tmp & 7u))), eu32(e, (uint32_t)(note + X86_X87_NOTE_FOP));
        emit_store_imm8(e, tmp, note + X86_X87_NOTE_FIP_SET, 1);
        emit_store_imm16(e, tmp, note + X86_X87_NOTE_FDP_SET, 1); // and FDS unknown
    } else {
        uint64_t fip = fninit ? 0 : guest_rip;
        uint32_t fop = fninit ? 0 : (uint32_t)((guest->opcode & 7u) << 8 | guest->modrm);
        emit_store_imm32(e, tmp, note + X86_X87_NOTE_FIP, (uint32_t)fip);
        emit_store_imm32(e, tmp, note + X86_X87_NOTE_FIP + 4, (uint32_t)(fip >> 32));
        emit_store_imm32(e, tmp, note + X86_X87_NOTE_FOP, fop | 1u << 16); // and X86_X87_NOTE_FIP_SET
        if (fninit || (mem && d->is_rip_rel)) {
            int32_t disp = 0;
            if (mem) memcpy(&disp, raw + d->disp_pos, 4);
            uint64_t fdp = fninit ? 0 : guest_next + (uint64_t)(int64_t)disp;
            emit_store_imm32(e, tmp, note + X86_X87_NOTE_FDP, (uint32_t)fdp);
            emit_store_imm32(e, tmp, note + X86_X87_NOTE_FDP + 4, (uint32_t)(fdp >> 32));
            emit_store_imm16(e, tmp, note + X86_X87_NOTE_FDP_SET, (uint16_t)(fninit ? 1 : (operand_segment(guest_raw, guest) + 1) << 8 | 1));
        } else if (mem) {
            emit_mem_disp32(e, 0x89u, tmp2, tmp, note + X86_X87_NOTE_FDP);
            emit_store_imm16(e, tmp, note + X86_X87_NOTE_FDP_SET, (uint16_t)((operand_segment(guest_raw, guest) + 1) << 8 | 1));
        }
    }
    emit_scratch_restore2(e, &s);
    emit_scratch_restore(e, &s, 0);
}

// Rewrites an instruction whose operand has an FS or GS prefix to use the guest's base,
// from the thread state, without touching RFLAGS or the
// guest's red zone: a scratch register (emit_scratch_save) takes fs base + base (or + the
// RIP-relative address), and the instruction runs with it as its base. This works the same for
// every encoding, EVEX's compressed displacement and VSIB's vector index included, since only the
// base changes. A 32-bit address size (67) in 64-bit code is the exception (emit_addr32_operand):
// there the segment's base is added to the offset after it is cut to 32 bits, which the instruction
// with a base of fs base + base would not do.
static void emit_segment_base(X86Emit *e, const X86Decoded *d, unsigned reg) {
    if (d->has_gs) emit_mem_disp32(e, 0x8bu, reg, reg, X86_GS_BASE);
    else emit_load_mem_disp8(e, reg, reg, X86_FS_BASE);
}

// A memory operand with a 32-bit address size (67) in 64-bit code, where the instruction cannot
// keep its 67: an FS or GS operand, and any operand of a window that adds a delta. The offset, base
// + index * scale + displacement or EIP + displacement, is cut to 32 bits and zero-extended, and
// the segment's base is added to it whole (Intel SDM vol. 1, 3.3.7; x86_insn_operand_address). The
// mingw CRT reads the TEB so (65 67 48 8B 00, mov rax, gs:[eax]), and Wine 12 puts it above 4 GiB,
// where cutting segment base + offset as a whole faults; a window's delta, likewise, is not to be
// cut, nor the high half of a base register to count. 32-bit code (e->compat), whose operands the
// lowering gives a 67 each, wraps the whole linear address at 4 GiB instead: that is the
// instruction with its 67 kept (emit_segment_rewritten). Two scratch registers: tmp2 = the offset
// (a 67 LEA of the guest's own registers, which cuts it; RSP as a base the guest's, from the host
// address a window keeps in it), tmp = the segment's base + tmp2, a window's delta added as
// emit_segment_rewritten adds it, and the instruction runs on [tmp] with a 64-bit address: no
// index, no displacement, no 67. EVEX's compressed disp8, which LEA cannot scale, stays as encoded:
// only a 32-bit offset that it alone carries past 4 GiB is not cut. A vector index (VSIB) has an
// offset per element, which no base register holds: a ud2 (SIGILL; compilers do not emit one so),
// and 1, as emit_plain_body returns for one it cannot place.
static int emit_addr32_operand(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip) {
    if (has_vsib(d)) {
        if (e->held_count) emit_fixup(e, 0);
        eb(e, 0x0fu); eb(e, 0x0bu); // ud2
        return 1;
    }
    uint32_t avoid = named_gprs(d);
    unsigned tmp = pick_free_tmp(avoid, can_use_r8_r15(d));
    unsigned tmp2 = pick_free_tmp(avoid | 1u << tmp, 1);
    int base = mem_base(d), segment = d->has_fs || d->has_gs;
    Scratch s = emit_scratch_save(e, d, tmp, (int)tmp2, segment);
    if (d->is_rip_rel) {
        int32_t disp32;
        memcpy(&disp32, raw + d->disp_pos, 4);
        emit_movabs(e, tmp2, (uint32_t)(guest_next_rip + (uint64_t)(int64_t)disp32));
    } else if (e->window && base == 4) {
        x86_window_guest_rsp(e, tmp2, 0);
        emit_operand_lea(e, raw, d, tmp2, (int)tmp2);
    } else {
        emit_operand_lea(e, raw, d, tmp2, base);
    }
    if (segment) {
        emit_segment_base(e, d, tmp);
        emit_lea_add(e, tmp, tmp2);
    } else {
        emit_mov_rr(e, tmp, tmp2);
    }
    if (x86_window_by_delta(e)) {
        emit_mov_rr(e, tmp2, tmp);
        x86_window_chunk_index(e, tmp2);
        emit_scratch_fixup(e, &s, 1);
        x86_window_chunk_load(e, tmp2, 0);
        emit_lea_add(e, tmp, tmp2);
    }
    emit_scratch_restore2(e, &s);
    emit_scratch_fixup(e, &s, 0);
    if (e->window == X86_WINDOW_LINEAR) eb(e, 0x65u); // the address in tmp is the guest's
    int evex_disp8 = d->has_vex == 4 && d->disp_size == 1;
    // tmp is r8 to r15 only where the instruction has a REX or a three-byte prefix, and the
    // instruction loses its 67 and any SIB or displacement: it is placed, and no longer.
    if (!x86_window_emit_operand(e, raw, d, tmp, -1, 0, evex_disp8 ? X86_OPERAND_KEEP : X86_OPERAND_NONE, 0))
        e->overflow = 1;
    emit_scratch_restore(e, &s, rsp_change(d));
    return 0;
}

// 1 where the instruction is a ud2 (emit_addr32_operand), else 0.
static int emit_segment_rewritten(X86Emit *e, const unsigned char *raw, const X86Decoded *d,
                                  uint64_t guest_next_rip) {
    if (d->has_67 && !e->compat) return emit_addr32_operand(e, raw, d, guest_next_rip);
    // Fast path: mov r64, fs:[disp32]  (64 48/4C 8B [mod=0,rm=4] 25 [disp32])
    if (!x86_window_by_delta(e) && d->map == 0 && d->opcode == 0x8bu && d->has_rex && (d->ext & 8u) &&
        d->has_modrm && (d->modrm >> 6) == 0 && (d->modrm & 7u) == 4 &&
        d->has_sib && d->sib == 0x25u && d->disp_size == 4) {
        unsigned dst = modrm_reg(d);
        int32_t disp32;
        memcpy(&disp32, raw + d->disp_pos, 4);
        emit_load_thread_state(e, dst);
        emit_segment_base(e, d, dst);
        // mov dst, [dst + disp32]. A fault there is the guest instruction's, with dst holding the
        // segment's base rather than the guest's value (which it never keeps aside: this is every
        // stack protector's load of fs:[0x28]).
        emit_fixup(e, 0);
        if (e->window == X86_WINDOW_LINEAR) eb(e, 0x65u);
        eb(e, 0x48u | ((dst >> 3) << 2) | (dst >> 3));
        eb(e, 0x8bu);
        if ((dst & 7u) == 4) {
            eb(e, 0x84u | ((dst & 7u) << 3));
            eb(e, 0x24u);
        } else {
            eb(e, 0x80u | ((dst & 7u) << 3) | (dst & 7u));
        }
        eu32(e, (uint32_t)disp32);
        return 0;
    }

    uint32_t avoid = named_gprs(d);
    unsigned tmp = pick_free_tmp(avoid, can_use_r8_r15(d));
    int base = mem_base(d);
    // fs:[rip + disp32]: the guest address it names goes through a second scratch register; so does
    // the window's base, to take from RSP based on it (window.h: RSP is a host address).
    int rsp_in_window = e->window && base == 4;
    int chunks = x86_window_by_delta(e);
    int tmp2 = d->is_rip_rel || rsp_in_window || chunks ? (int)pick_free_tmp(avoid | 1u << tmp, 1) : -1;
    Scratch s = emit_scratch_save(e, d, tmp, tmp2, 1);
    emit_segment_base(e, d, tmp);
    if (rsp_in_window && chunks) {
        x86_window_guest_rsp(e, (unsigned)tmp2, 0);
        emit_lea_add(e, tmp, (unsigned)tmp2);
    } else if (rsp_in_window) {
        emit_lea_add(e, tmp, 4);
        x86_window_subtract_base(e, tmp, (unsigned)tmp2);
        emit_scratch_restore2(e, &s);
    } else if (d->is_rip_rel) {
        int32_t disp32;
        memcpy(&disp32, raw + d->disp_pos, 4);
        emit_movabs(e, (unsigned)tmp2, guest_next_rip + (uint64_t)(int64_t)disp32);
        emit_lea_add(e, tmp, (unsigned)tmp2);
        if (!chunks) emit_scratch_restore2(e, &s);
    } else if (base >= 0) {
        emit_lea_add(e, tmp, (unsigned)base); // RSP as the base is the guest's (uses_rsp)
    }
    if (chunks) {
        // tmp = the segment's base + the operand's base, a guest address: tmp2 = the whole operand's,
        // then its chunk's delta, which tmp takes.
        emit_operand_lea(e, raw, d, (unsigned)tmp2, (int)tmp);
        x86_window_chunk_index(e, (unsigned)tmp2);
        emit_scratch_fixup(e, &s, 1);
        x86_window_chunk_load(e, (unsigned)tmp2, 0);
        emit_lea_add(e, tmp, (unsigned)tmp2);
        emit_scratch_restore2(e, &s);
    }
    emit_scratch_fixup(e, &s, 0);
    x86_emit_with_base(e, raw, d, tmp);
    emit_scratch_restore(e, &s, rsp_change(d));
    return 0;
}

// A chunked window's instruction with a guest memory operand (window.h, X86_WINDOW_CHUNKED_OPERAND): in
// borrowed registers (emit_scratch_save), tmp2 = the operand's guest address, then its chunk's delta
// (x86_window_chunk_delta), and tmp = the operand's base + that delta; the instruction runs with tmp
// for its base, its index and displacement as they are: host address = guest address + delta. A
// RIP-relative operand's guest address is the translation's to know: tmp = its delta + it.
// X86_WINDOW_REG's (window.h): the operand at r15 + its guest address. [base + disp] becomes
// [r15 + base + disp], [index * scale + disp32] and [disp32] take r15 for their base, and a
// RIP-relative one [r15 + its guest address] where that is a disp32: the instruction as it is
// otherwise, no instruction more. Others (base and index, a vector index, a 32-bit address size, a
// RIP-relative guest address beyond a disp32, an instruction that cannot take r15 so) go through a
// borrowed register, held in a window word: tmp = r15 + the base (or the whole guest address), and
// the instruction with tmp for its base.
// Whether the instruction names `base`, its memory operand's base, nowhere else: not in ModRM's reg
// field (whatever it names there), VEX's vvvv, as the index, or among the registers it uses
// implicitly (MUL, DIV, shifts by CL, CMPXCHG, CMPXCHG8B, MULX, PCMPxSTRx, MASKMOVQ).
static int base_alone(const X86Decoded *d, unsigned base) {
    enum { RAX = 1u << 0, RCX = 1u << 1, RDX = 1u << 2, RBX = 1u << 3, RDI = 1u << 7 };
    uint32_t named = 1u << modrm_reg(d);
    if (d->has_vex) named |= 1u << d->vvvv;
    if (d->has_sib) named |= 1u << (((d->sib >> 3) & 7u) | ((d->ext & 2u) << 2));
    uint8_t op = d->opcode;
    unsigned digit = (d->modrm >> 3) & 7u;
    if (d->map == 0 && !d->has_vex) {
        if ((op == 0xf6u || op == 0xf7u) && digit >= 4u) named |= RAX | RDX;
        if (op == 0xd2u || op == 0xd3u) named |= RCX;
    } else if (d->map == 1) {
        if (op == 0xa5u || op == 0xadu) named |= RCX;
        if (op == 0xb0u || op == 0xb1u) named |= RAX;
        if (op == 0xc7u) named |= RAX | RBX | RCX | RDX;
        if (op == 0xf7u) named |= RDI;
    } else if (d->map == 2) {
        if (op == 0xf6u) named |= RDX;
    } else if (d->map == 3) {
        if (op >= 0x60u && op <= 0x63u) named |= RAX | RCX | RDX;
    }
    return !(named & 1u << base);
}

static void emit_reg_operand(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip) {
    enum { R15 = 15 };
    int base = mem_base(d);
    unsigned index = d->has_sib ? (((d->sib >> 3) & 7u) | ((d->ext & 2u) << 2)) : 4u;
    int indexed = d->has_sib && (index != 4u || has_vsib(d));
    uint64_t target = 0;
    if (d->is_rip_rel) {
        int32_t disp32;
        memcpy(&disp32, raw + d->disp_pos, 4);
        target = guest_next_rip + (uint64_t)(int64_t)disp32;
        if (d->has_67) target = (uint32_t)target; // EIP-relative
    }
    if (!d->has_67 && !has_vsib(d)) {
        // At the start of the instruction's translation a fault is the instruction's as it is; past
        // an enclosing rewrite's start, its fixup puts back what that holds.
        size_t fixups = e->fixup_count;
        if (e->held_count) emit_fixup(e, 0);
        int placed = 0;
        if (d->is_rip_rel) {
            if ((uint64_t)(int64_t)(int32_t)target == target)
                placed = x86_window_emit_operand(e, raw, d, R15, -1, 0, X86_OPERAND_DISP32, (int32_t)target);
        } else if (base >= 0 && !indexed) {
            placed = x86_window_emit_operand(e, raw, d, R15, base, 0, X86_OPERAND_KEEP, 0);
        } else if (base < 0) {
            placed = x86_window_emit_operand(e, raw, d, R15, indexed ? (int)index : -1, indexed ? d->sib >> 6 : 0,
                                             X86_OPERAND_KEEP, 0);
        }
        if (placed) return;
        e->fixup_count = fixups;
        // [base + index * scale + disp], the base nothing else in the instruction: the base made a
        // host address in place, the instruction as it is, and the base the guest's again by ~r15 + 1.
        if (base >= 0 && indexed && base_alone(d, (unsigned)base)) {
            emit_lea_add(e, (unsigned)base, R15);
            fixup_restore(emit_fixup(e, 0), (unsigned)base, X86_RESTORE_UNBASE, 0);
            ebytes(e, raw, d->len);
            eb(e, 0x49u); eb(e, 0xf7u); eb(e, 0xd7u); // not r15
            // lea base, [base + r15 + 1]
            eb(e, (uint8_t)(0x4au | ((unsigned)base >> 3) << 2 | (unsigned)base >> 3));
            eb(e, 0x8du);
            eb(e, (uint8_t)(0x84u | ((unsigned)base & 7u) << 3));
            eb(e, (uint8_t)(7u << 3 | ((unsigned)base & 7u)));
            eu32(e, 1);
            eb(e, 0x49u); eb(e, 0xf7u); eb(e, 0xd7u); // not r15
            return;
        }
    }
    unsigned tmp = pick_free_tmp(named_gprs(d), can_use_r8_r15(d));
    x86_window_word(e, 1, tmp, X86_WINDOW_WORD_HOLD2);
    if (d->is_rip_rel) {
        emit_movabs(e, tmp, target);
        emit_lea_add(e, tmp, R15);
    } else if (d->has_67) {
        emit_operand_lea(e, raw, d, tmp, base); // the whole guest address, zero-extended from 32 bits
        emit_lea_add(e, tmp, R15);
    } else if (base >= 0) {
        // lea tmp, [r15 + base]
        eb(e, (uint8_t)(0x49u | (tmp >> 3) << 2 | ((unsigned)base >> 3) << 1));
        eb(e, 0x8du);
        eb(e, (uint8_t)(0x04u | (tmp & 7u) << 3));
        eb(e, (uint8_t)(((unsigned)base & 7u) << 3 | 7u));
    } else {
        emit_mov_rr(e, tmp, R15);
    }
    fixup_restore(emit_fixup(e, 0), tmp, X86_RESTORE_HOLD, X86_WINDOW_WORD_HOLD2);
    if (d->has_67) x86_window_emit_operand(e, raw, d, tmp, -1, 0, X86_OPERAND_NONE, 0); // [tmp] (no REX to add: tmp is no r8 to r15 then)
    else x86_emit_with_base(e, raw, d, tmp);
    x86_window_word(e, 0, tmp, X86_WINDOW_WORD_HOLD2);
}

void x86_emit_chunked_operand(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip) {
    if (e->window == X86_WINDOW_REG) {
        emit_reg_operand(e, raw, d, guest_next_rip);
        return;
    }
    if (d->has_67 && !has_vsib(d)) { // the delta, and a base's high half, outside the 32-bit cut
        emit_addr32_operand(e, raw, d, guest_next_rip);
        return;
    }
    uint32_t avoid = named_gprs(d);
    unsigned tmp = pick_free_tmp(avoid, can_use_r8_r15(d));
    if (d->is_rip_rel) {
        int32_t disp32;
        memcpy(&disp32, raw + d->disp_pos, 4);
        uint64_t target = guest_next_rip + (uint64_t)(int64_t)disp32;
        int beyond = (uint64_t)(int64_t)(int32_t)target != target;
        int tmp2 = beyond ? (int)pick_free_tmp(avoid | 1u << tmp, 1) : -1;
        Scratch s = emit_scratch_save(e, d, tmp, tmp2, 0);
        emit_scratch_fixup(e, &s, beyond);
        x86_window_chunk_entry(e, tmp, target);
        if (beyond) {
            emit_movabs(e, (unsigned)tmp2, target);
            emit_lea_add(e, tmp, (unsigned)tmp2);
            emit_scratch_restore2(e, &s);
        } else {
            // lea tmp, [tmp + target]
            eb(e, (uint8_t)(0x48u | (tmp >> 3) << 2 | (tmp >> 3)));
            eb(e, 0x8du);
            eb(e, (uint8_t)(0x84u | (tmp & 7u) << 3));
            eb(e, (uint8_t)(0x20u | (tmp & 7u)));
            eu32(e, (uint32_t)(int32_t)target);
        }
        emit_scratch_fixup(e, &s, 0);
        x86_emit_with_base(e, raw, d, tmp);
        emit_scratch_restore(e, &s, rsp_change(d));
        return;
    }
    int base = mem_base(d);
    int indexed = d->has_sib && ((((d->sib >> 3) & 7u) | ((d->ext & 2u) << 2)) != 4 || has_vsib(d));
    if (!indexed) {
        // No index: one register, the delta, which the instruction takes for its index; without a
        // base either ([disp32]), for its base, with the guest's address the translation knows.
        Scratch s = emit_scratch_save(e, d, tmp, -1, 0);
        if (base >= 0) {
            emit_operand_lea(e, raw, d, tmp, base);
            x86_window_chunk_index(e, tmp);
            emit_scratch_fixup(e, &s, 0);
            x86_window_chunk_load(e, tmp, 0);
            emit_scratch_fixup(e, &s, 0);
            emit_insn_with_index(e, raw, d, tmp);
        } else {
            int32_t disp32;
            memcpy(&disp32, raw + d->disp_pos, 4);
            emit_scratch_fixup(e, &s, 0);
            x86_window_chunk_entry(e, tmp, (uint64_t)(int64_t)disp32);
            emit_scratch_fixup(e, &s, 0);
            x86_emit_with_base(e, raw, d, tmp);
        }
        emit_scratch_restore(e, &s, rsp_change(d));
        return;
    }
    unsigned tmp2 = pick_free_tmp(avoid | 1u << tmp, 1);
    Scratch s = emit_scratch_save(e, d, tmp, (int)tmp2, 0);
    emit_operand_lea(e, raw, d, tmp2, base);
    x86_window_chunk_index(e, tmp2);
    emit_scratch_fixup(e, &s, 1);
    x86_window_chunk_load(e, tmp2, 0);
    emit_mov_rr(e, tmp, tmp2);
    if (base >= 0) emit_lea_add(e, tmp, (unsigned)base);
    emit_scratch_restore2(e, &s);
    emit_scratch_fixup(e, &s, 0);
    x86_emit_with_base(e, raw, d, tmp);
    emit_scratch_restore(e, &s, rsp_change(d));
}

// Rewrite a RIP-relative instruction when target is outside +-2 GiB of shadow_base!
static void emit_far_rip_rel(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t target) {
    // Fast path for `lea r64, [rip + disp32]` -> `movabs r64, target`!
    if (d->map == 0 && d->opcode == 0x8du && d->has_rex && (d->ext & 8u) && !d->has_vex) {
        emit_movabs(e, modrm_reg(d), target);
        return;
    }
    // A load that sets a whole general register (but RSP): the register addresses it, its guest
    // value set aside as a scratch register's (emit_scratch_save) for the load's fixup, and not
    // taken back: the load sets it. One store more than addressing with the register alone, which
    // a fault there would find with the target in it, past the instruction's start.
    int legacy_prefix = 0;
    for (size_t i = 0; i < d->prefix_end; ++i) legacy_prefix |= x86_is_legacy_prefix(raw[i]);
    int whole_load = !d->has_vex && !legacy_prefix &&
                     ((d->map == 0 && d->opcode == 0x8bu) ||
                      (d->map == 1 && (d->opcode == 0xb6u || d->opcode == 0xb7u || d->opcode == 0xbeu || d->opcode == 0xbfu)));
    if (whole_load && modrm_reg(d) != 4) {
        Scratch s = emit_scratch_save(e, d, modrm_reg(d), -1, 0);
        emit_movabs(e, modrm_reg(d), target);
        emit_scratch_fixup(e, &s, 0);
        x86_emit_with_base(e, raw, d, modrm_reg(d));
        emit_move_rsp(e, s.lowered);
        return;
    }
    unsigned tmp = pick_free_tmp(named_gprs(d), can_use_r8_r15(d));
    Scratch s = emit_scratch_save(e, d, tmp, -1, 0);
    emit_movabs(e, tmp, target);
    emit_scratch_fixup(e, &s, 0);
    x86_emit_with_base(e, raw, d, tmp);
    emit_scratch_restore(e, &s, rsp_change(d));
}

static void emit_plain(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip);

// Loads the target of `call r/m64` or `jmp r/m64` into `reg` (rax or rcx) with the instruction's
// own operand, while every guest register still holds the value it addresses with (RSP as a base
// counted from `lowered` bytes below the guest's). Touches no RFLAGS.
// The load from memory may fault: the guest's `reg` then waits at [RSP + saved_disp] (emit_fixup).
static void emit_indirect_target(X86Emit *e, const unsigned char *raw, const X86Decoded *d,
                                 uint64_t guest_next_rip, int32_t lowered, unsigned reg, int32_t saved_disp) {
    uint8_t mod = d->modrm >> 6;
    uint8_t rm = d->modrm & 7u;
    if (e->window == X86_WINDOW_REG && mod == 3 && (rm | (d->ext & 1u) << 3) == 15u) {
        x86_window_word(e, 0, reg, X86_WINDOW_WORD_R15); // the guest's r15
        return;
    }
    if (e->window == X86_WINDOW_REG && mod != 3 && mem_base(d) != 4 && !d->has_fs && !d->has_gs) {
        // mov reg, the operand: as the mode emits the load (r15 and all), the guest's reg held.
        unsigned char load[16];
        size_t n = 0;
        for (size_t i = 0; i < d->prefix_end; ++i)
            if (raw[i] != 0x64u && raw[i] != 0x65u) load[n++] = raw[i];
        load[n++] = (uint8_t)(0x48u | (d->ext & 3u)); // REX.W, and the guest's X and B
        load[n++] = 0x8bu;
        memcpy(load + n, raw + d->modrm_pos, d->len - d->modrm_pos);
        load[n] = (uint8_t)((load[n] & 0xc7u) | reg << 3);
        n += d->len - d->modrm_pos;
        X86Decoded loaded;
        if (n > 15 || x86_decode_like(load, n, &loaded, d) || loaded.len != n) {
            e->overflow = 1; // (never: one byte longer at most, a REX for FF's none)
            return;
        }
        int32_t bias = e->fixup_rsp_bias;
        e->fixup_rsp_bias += lowered;
        emit_hold(e, reg, X86_RESTORE_STACK, saved_disp);
        emit_plain(e, load, &loaded, guest_next_rip);
        emit_unhold(e);
        e->fixup_rsp_bias = bias;
        return;
    }
    // An index r15 with RSP for the base: the guest's r15 in r15 for the load, the base after.
    if (e->window == X86_WINDOW_REG && mod != 3 && mem_base(d) == 4 && d->has_sib &&
        ((((d->sib >> 3) & 7u) | ((d->ext & 2u) << 2)) == 15u)) {
        x86_window_word(e, 0, 15, X86_WINDOW_WORD_R15);
        e->window = X86_WINDOW_NONE; // RSP's memory is the host's: the load as outside a window
        emit_indirect_target(e, raw, d, guest_next_rip, lowered, reg, saved_disp);
        e->window = X86_WINDOW_REG;
        x86_window_word(e, 0, 15, X86_WINDOW_WORD_BASE);
        return;
    }
    if (x86_window_by_delta(e) && mod != 3 && mem_base(d) != 4) {
        // The operand's guest address in a borrowed register (in the slot below reg's while it is
        // borrowed), reg = its chunk's delta, then the load from the host address.
        unsigned held = pick_free_tmp(named_gprs(d) | 1u << reg, 1);
        int32_t held_disp = saved_disp - 8;
        emit_store_rsp(e, held, held_disp);
        if (d->is_rip_rel) {
            int32_t disp32;
            memcpy(&disp32, raw + d->disp_pos, 4);
            emit_movabs(e, held, guest_next_rip + (uint64_t)(int64_t)disp32);
        } else {
            emit_operand_lea(e, raw, d, held, mem_base(d));
        }
        emit_mov_rr(e, reg, held);
        x86_window_chunk_index(e, reg);
        X86FaultFixup *f = emit_fixup(e, lowered);
        fixup_restore(f, reg, X86_RESTORE_STACK, saved_disp);
        fixup_restore(f, held, X86_RESTORE_STACK, held_disp);
        x86_window_chunk_load(e, reg, 0);
        f = emit_fixup(e, lowered);
        fixup_restore(f, reg, X86_RESTORE_STACK, saved_disp);
        fixup_restore(f, held, X86_RESTORE_STACK, held_disp);
        // mov reg, [held + reg]
        eb(e, (uint8_t)(0x48u | (reg >> 3) << 2 | (reg >> 3) << 1 | held >> 3));
        eb(e, 0x8bu);
        eb(e, (uint8_t)(0x44u | (reg & 7u) << 3));
        eb(e, (uint8_t)((reg & 7u) << 3 | (held & 7u)));
        eb(e, 0);
        emit_load_rsp(e, held, held_disp);
        return;
    }
    if (mod != 3) fixup_restore(emit_fixup(e, lowered), reg, X86_RESTORE_STACK, saved_disp); // see the last movabs below
    if (d->is_rip_rel) {
        int32_t disp32;
        memcpy(&disp32, raw + d->disp_pos, 4);
        uint64_t slot_addr = guest_next_rip + (uint64_t)(int64_t)disp32;
        emit_movabs(e, reg, slot_addr);
        if (e->fixups && e->fixup_count) e->fixups[e->fixup_count - 1].shadow_offset = (uint16_t)e->len;
        if (e->window == X86_WINDOW_LINEAR) eb(e, 0x65u); // a guest address
        eb(e, 0x48u); eb(e, 0x8bu); eb(e, (uint8_t)(reg << 3 | reg)); // mov reg, [reg]
    } else if (mod == 3) {
        unsigned src = rm | ((d->ext & 1u) << 3);
        if (src == 4 && e->window) {
            x86_window_guest_rsp(e, reg, lowered); // the guest's RSP, a guest address
        } else if (src == 4 && lowered) {
            emit_rsp_mem(e, 0x8du, reg, lowered); // lea reg, [rsp + lowered]: the guest's RSP
        } else if (src != reg) {
            eb(e, 0x48u | ((src >> 3) << 2));
            eb(e, 0x89u);
            eb(e, 0xc0u | ((src & 7u) << 3) | reg); // mov reg, src
        }
    } else if (mem_base(d) == 4 && lowered) {
        // [rsp + index * scale + disp]: the same with the displacement counted from the lowered RSP.
        int32_t disp = 0;
        if (mod == 1) disp = (int8_t)raw[d->disp_pos];
        else if (mod == 2) memcpy(&disp, raw + d->disp_pos, 4);
        int64_t moved = (int64_t)disp + lowered;
        if (moved > INT32_MAX) e->overflow = 1;
        eb(e, 0x48u | (d->ext & 2u)); // REX.W, and X for the index
        eb(e, 0x8bu);
        eb(e, 0x84u | reg << 3); // mov reg, [SIB + disp32]
        eb(e, d->sib);
        eu32(e, (uint32_t)(int32_t)moved);
    } else {
        // Memory operand [mem]: `mov reg, [mem]` with the guest's REX.X and REX.B, mod and rm.
        if (e->window == X86_WINDOW_LINEAR && mem_base(d) != 4) eb(e, 0x65u); // a guest address (RSP's is the host's)
        eb(e, 0x48u | (d->ext & 3u));
        eb(e, 0x8bu);
        eb(e, (uint8_t)((d->modrm & 0xc7u) | reg << 3));
        size_t tail_start = d->modrm_pos + 1;
        ebytes(e, raw + tail_start, d->len - tail_start);
    }
}

// `call r/m64` (FF /2) or `jmp r/m64` (FF /4): loads the target (emit_indirect_target), then jumps
// there. Touches no RFLAGS and nothing in the red zone.
//
// Where the block has inline target sites (inline_sites) the target goes to rcx and is compared
// with the site's first target inline (emit_inline_compare); otherwise it goes to rax and to the
// lookup (emit_indirect_jump).
static void emit_indirect_rm(X86Emit *e, const unsigned char *raw, const X86Decoded *d,
                             uint64_t guest_next_rip, int is_call) {
    X86SiteKind kind = is_call ? X86_SITE_CALL : X86_SITE_JMP;
    // RSP and the guest register the target goes in go where emit_indirect_jump expects them,
    // from the guest's RSP after a call's push. Where RSP stays, a call pushes the return
    // address after the target is loaded.
    int32_t lowered = stage_lowering(e) ? stage_lowering(e) + (is_call ? 8 : 0) : 0;
    int32_t before_push = is_call && !lowered ? 8 : 0;
    emit_move_rsp(e, -lowered);
    if (inline_sites(e)) {
        emit_store_rsp(e, 1, stage_slot(e, STAGE_RCX) - before_push);
        emit_indirect_target(e, raw, d, guest_next_rip, lowered, 1, stage_slot(e, STAGE_RCX) - before_push);
        if (is_call && lowered) {
            // The guest return address at the guest's RSP, through rax when it is no imm32.
            if ((uint64_t)(int64_t)(int32_t)guest_next_rip == guest_next_rip) {
                emit_store_guest_ret(e, guest_next_rip, stage_lowering(e));
            } else {
                emit_store_rsp(e, 0, stage_slot(e, STAGE_RAX));
                emit_movabs(e, 0, guest_next_rip);
                emit_store_rsp(e, 0, stage_lowering(e));
                emit_load_rsp(e, 0, stage_slot(e, STAGE_RAX));
            }
        } else if (is_call) {
            emit_push_guest_ret(e, guest_next_rip);
        }
        // The target, for the lookup and the stub, which find rcx compared.
        emit_store_rsp(e, 1, stage_slot(e, STAGE_TARGET));
        emit_inline_compare(e, kind);
        emit_inline_lookup(e, stage_slot(e, STAGE_TARGET), kind);
        return;
    }
    emit_store_rsp(e, 0, stage_slot(e, STAGE_RAX) - before_push);
    emit_indirect_target(e, raw, d, guest_next_rip, lowered, 0, stage_slot(e, STAGE_RAX) - before_push);
    int rcx_staged = 0;
    if (is_call && lowered) rcx_staged = emit_store_guest_ret(e, guest_next_rip, stage_lowering(e));
    else if (is_call) emit_push_guest_ret(e, guest_next_rip);
    emit_indirect_jump(e, rcx_staged, kind);
}

// An instruction that does not branch: as it is (ALU, FP, SSE/AVX, ordinary loads and stores,
// push and pop), with an fs: memory operand rewritten to the guest's fs base, or with a
// RIP-relative operand kept pointing at the guest address it names. `guest_next_rip` is the
// address of the guest instruction after it, which a RIP-relative operand counts from.
static int emit_plain_body(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip);

// X86_WINDOW_REG (window.h): an instruction that names r15 runs with the guest's r15 from its
// window word, in r15 itself (x86_window_r15_plan: DIRECT) or in a register that takes its place,
// whose own value waits in a window word meanwhile (RENAMED); r15 the base, and the guest's r15 in
// its word, again after. 0 for an instruction that does not name r15.
static int emit_r15(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip) {
    X86R15Plan plan;
    x86_window_r15_plan(e, raw, d, &plan);
    if (plan.how == X86_R15_NONE) return 0;
    size_t start = e->len, fixups = e->fixup_count;
    int unsupported;
    if (plan.how == X86_R15_MEMORY) {
        // Past an enclosing rewrite's start, a fault (a push or pop, a division) puts back what it holds.
        if (e->held_count) emit_fixup(e, 0);
        ebytes(e, plan.bytes, plan.length);
        if (plan.zero_high) { // mov dword ptr gs:[window_slot + X86_WINDOW_WORD_R15 + 4], 0
            eb(e, 0x65u); eb(e, 0xc7u); eb(e, 0x04u); eb(e, 0x25u);
            eu32(e, (uint32_t)(e->window_slot + X86_WINDOW_WORD_R15 + 4));
            eu32(e, 0);
        }
        return 1;
    }
    if (plan.how == X86_R15_DIRECT) {
        if (plan.loads) x86_window_word(e, 0, 15, X86_WINDOW_WORD_R15);
        emit_fixup(e, 0); // a fault (a push, a pop, a division) with every guest register as at the start
        unsupported = emit_plain_body(e, raw, d, guest_next_rip);
        if (plan.writes) x86_window_word(e, 1, 15, X86_WINDOW_WORD_R15);
        x86_window_word(e, 0, 15, X86_WINDOW_WORD_BASE);
    } else if (plan.base_only) {
        // r15 in the operand's address alone: [r15 + tmp + disp] where it is the base and there is
        // no index, else tmp = the whole guest address, and [r15 + tmp].
        x86_window_word(e, 1, plan.tmp, X86_WINDOW_WORD_HOLD);
        x86_window_word(e, 0, plan.tmp, X86_WINDOW_WORD_R15);
        const X86Decoded *rd = &plan.decoded;
        int indexed = rd->has_sib && (((rd->sib >> 3) & 7u) | ((rd->ext & 2u) << 2)) != 4u;
        size_t at = e->len, fixups_now = e->fixup_count;
        fixup_restore(emit_fixup(e, 0), plan.tmp, X86_RESTORE_HOLD, X86_WINDOW_WORD_HOLD);
        if (indexed || rd->has_67 || !x86_window_emit_operand(e, plan.bytes, rd, 15, (int)plan.tmp, 0, X86_OPERAND_KEEP, 0)) {
            e->len = at, e->fixup_count = fixups_now;
            emit_operand_lea(e, plan.bytes, rd, plan.tmp, mem_base(rd)); // (32 bits, zero-extended, with 67)
            fixup_restore(emit_fixup(e, 0), plan.tmp, X86_RESTORE_HOLD, X86_WINDOW_WORD_HOLD);
            // (It has a REX for tmp, and [r15 + tmp] is no longer than the operand was.)
            if (!x86_window_emit_operand(e, plan.bytes, rd, 15, (int)plan.tmp, 0, X86_OPERAND_NONE, 0)) e->overflow = 1;
        }
        x86_window_word(e, 0, plan.tmp, X86_WINDOW_WORD_HOLD);
        unsupported = 0;
    } else {
        x86_window_word(e, 1, plan.tmp, X86_WINDOW_WORD_HOLD);
        if (plan.loads) x86_window_word(e, 0, plan.tmp, X86_WINDOW_WORD_R15);
        emit_hold(e, plan.tmp, X86_RESTORE_HOLD, X86_WINDOW_WORD_HOLD);
        unsupported = emit_plain_body(e, plan.bytes, &plan.decoded, guest_next_rip);
        emit_unhold(e);
        if (plan.writes) x86_window_word(e, 1, plan.tmp, X86_WINDOW_WORD_R15);
        x86_window_word(e, 0, plan.tmp, X86_WINDOW_WORD_HOLD);
    }
    if (unsupported) {
        e->len = start;
        e->fixup_count = fixups;
        eb(e, 0x0fu); eb(e, 0x0bu); // ud2
    }
    return 1;
}

static void emit_plain(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip) {
    if (e->window == X86_WINDOW_REG && emit_r15(e, raw, d, guest_next_rip)) return;
    emit_plain_body(e, raw, d, guest_next_rip);
}

// emit_plain, but for r15 in a reg window: 1 where the window mode cannot place the instruction,
// which then is a ud2 (SIGILL).
static int emit_plain_body(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip) {
    // An fs: memory operand. On an instruction without one, the prefix does nothing (the ones it
    // would apply to are the engine's, X86_SYSTEM_SEGMENT_STRING, or the decoder refuses them).
    if ((d->has_fs || d->has_gs) && d->has_modrm && (d->modrm >> 6) != 3 &&
        !(d->map == 0 && d->opcode == 0x8d))
        return emit_segment_rewritten(e, raw, d, guest_next_rip);
    // Code of a guest window (window.h): what the mode emits, or SIGILL where it cannot.
    if (e->window) {
        size_t start = e->len, fixups = e->fixup_count;
        X86WindowResult placed = x86_window_emit(e, raw, d, guest_next_rip);
        if (placed == X86_WINDOW_EMITTED) return 0;
        if (placed == X86_WINDOW_CHUNKED_OPERAND) {
            x86_emit_chunked_operand(e, raw, d, guest_next_rip);
            return 0;
        }
        if (placed == X86_WINDOW_FAR) {
            int32_t disp32;
            memcpy(&disp32, raw + d->disp_pos, 4);
            emit_far_rip_rel(e, raw, d, guest_next_rip + (uint64_t)(int64_t)disp32);
            return 0;
        }
        if (placed == X86_WINDOW_UNSUPPORTED) {
            e->len = start;
            e->fixup_count = fixups;
            eb(e, 0x0fu); eb(e, 0x0bu); // ud2
            return 1;
        }
        // Past an enclosing rewrite's start (a reg window's r15), a fault is the instruction's with
        // what that holds put back.
        if (e->held_count) emit_fixup(e, 0);
    }
    // A RIP-relative operand: the disp32 adjusted to the translation's address, or a far
    // rewrite when the guest address is out of its reach.
    if (d->is_rip_rel) {
        int32_t disp32;
        memcpy(&disp32, raw + d->disp_pos, 4);
        uint64_t target = guest_next_rip + (uint64_t)(int64_t)disp32;
        int64_t shadow_next = (int64_t)(e->shadow_base + e->len + d->len);
        int64_t new_disp = (int64_t)target - shadow_next;
        if (!e->position_independent && new_disp >= INT32_MIN && new_disp <= INT32_MAX) {
            size_t start = e->len;
            ebytes(e, raw, d->len);
            int32_t nd = (int32_t)new_disp;
            if (!e->overflow) memcpy(e->buf + start + d->disp_pos, &nd, 4);
        } else {
            emit_far_rip_rel(e, raw, d, target);
        }
        return 0;
    }
    ebytes(e, raw, d->len);
    return 0;
}

// Emits the instruction without its F3 prefix (GUEST_ISA_LEGACY: LZCNT as BSR, TZCNT as BSF), or,
// with `as_mov`, as a MOV that loads its source operand into its destination register
// (GUEST_ISA_EMULATE: the engine then computes the result from that register). Its other prefixes,
// REX and operands stay, so its memory operand is addressed (and faults) as the guest's would be.
// Returns 0 when the result is not an instruction the translator knows (it always is).
static int emit_rewritten(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t guest_next_rip,
                          int as_mov) {
    unsigned char bytes[16];
    size_t n = 0;
    for (size_t i = 0; i < d->prefix_end; ++i)
        if (x86_is_legacy_prefix(raw[i]) && raw[i] != 0xf3u && !(as_mov && raw[i] == 0xf2u)) bytes[n++] = raw[i];
    if (d->has_rex) bytes[n++] = d->rex;
    size_t from = d->opcode_pos;
    if (as_mov) {
        bytes[n++] = 0x8bu; // mov r, r/m
        from = d->modrm_pos;
    }
    memcpy(bytes + n, raw + from, d->len - from);
    n += d->len - from;
    X86Decoded rewritten;
    if (x86_decode_like(bytes, n, &rewritten, d)) {
        e->overflow = 1;
        return 0;
    }
    emit_plain(e, bytes, &rewritten, guest_next_rip);
    return 1;
}

// MOV r/m, CS and MOV r/m, SS (8C /1, /2) in 64-bit code, as the move of a constant: 64-bit code
// runs with Linux's __USER_CS, and SS is always __USER_DS (the engine loads no other: MOV SS and
// POP SS take only it, sigreturn and ptrace keep it; engine/shadow/x86_64_system.c,
// load_segment). Wine's system call dispatcher stores both on every call, each a trap of the
// engine's before (05-engine.md, "段寄存器的读"). A register takes the selector as MOV r, imm
// of the operand size (16 bits keep the rest of the register, 32 and 64 bits clear it); memory
// takes 16 bits whatever the operand size, as MOV r/m16, imm16 (66 C7 /0) with the guest's
// prefixes, REX (without W) and address, which then faults as the guest's would. A LOCK (#UD),
// F2 or F3 prefix goes to the engine as before. Returns 0 with `out` and `out_d`, or -1.
static int lower_segment_read(const unsigned char *raw, const X86Decoded *d, unsigned char out[16], X86Decoded *out_d) {
    enum { USER_CS = 0x33, USER_DS = 0x2b }; // engine/shadow/x86_64_internal.h: X86_USER_CS, X86_USER_DS
    unsigned segment = (d->modrm >> 3) & 7u;
    if (d->compat || d->has_vex || d->map != 0 || d->opcode != 0x8cu || !d->has_modrm || (segment != 1 && segment != 2))
        return -1;
    for (size_t i = 0; i < d->prefix_end; ++i)
        if (raw[i] == 0xf0u || raw[i] == 0xf2u || raw[i] == 0xf3u) return -1;
    uint16_t selector = segment == 1 ? USER_CS : USER_DS;
    size_t n = 0;
    if (d->modrm >> 6 == 3) {
        unsigned target = (d->modrm & 7u) | (d->ext & 1u) << 3;
        int narrow = d->has_66 && !(d->ext & 8u);
        if (narrow) out[n++] = 0x66u;
        if (target >= 8) out[n++] = 0x41u;
        out[n++] = (unsigned char)(0xb8u + (target & 7u));
        out[n++] = (unsigned char)selector;
        out[n++] = (unsigned char)(selector >> 8);
        if (!narrow) {
            out[n++] = 0;
            out[n++] = 0;
        }
    } else {
        for (size_t i = 0; i < d->prefix_end; ++i)
            if (raw[i] != 0x66u) out[n++] = raw[i];
        out[n++] = 0x66u;
        if (d->has_rex) out[n++] = (unsigned char)(d->rex & ~8u);
        out[n++] = 0xc7u;
        out[n++] = (unsigned char)(d->modrm & 0xc7u);
        size_t rest = d->len - d->modrm_pos - 1; // SIB and displacement: 8C has no immediate
        if (n + rest + 2 > 15) return -1;
        memcpy(out + n, raw + d->modrm_pos + 1, rest);
        n += rest;
        out[n++] = (unsigned char)selector;
        out[n++] = (unsigned char)(selector >> 8);
    }
    return x86_decode(out, n, out_d) || out_d->len != n ? -1 : 0;
}

// Whether the instruction names the fs or gs segment among its prefixes.
static int has_fs_gs_prefix(const unsigned char *raw, const X86Decoded *d) {
    for (size_t i = 0; i < d->prefix_end; ++i)
        if (raw[i] == 0x64u || raw[i] == 0x65u) return 1;
    return 0;
}

// Keep only an effective FS or GS override. emit_plain rewrites those operands to the guest
// segment bases, so guest GS accesses never reach the engine's host thread block. A REX among the
// legacy prefixes goes too: the CPU ignores it there, and without the prefix after it, it would be
// the instruction's (64 48 26 B8 is MOV EAX, imm32; 64 48 B8, MOV RAX, imm64).
static int drop_segment_overrides(const unsigned char *raw, X86Decoded *d, unsigned char bytes[16]) {
    size_t n = 0;
    for (size_t i = 0; i < d->len; ++i) {
        unsigned char b = raw[i];
        int segment = b == 0x26u || b == 0x2eu || b == 0x36u || b == 0x3eu || b == 0x64u || b == 0x65u;
        int ignored_rex = !d->compat && (b & 0xf0u) == 0x40u;
        if (i < d->prefix_end && (ignored_rex || (segment && !(b == 0x64u && d->has_fs) && !(b == 0x65u && d->has_gs))))
            continue;
        bytes[n++] = b;
    }
    return x86_decode_like(bytes, n, d, d);
}

// ---- 32-bit code (compat.h) --------------------------------------------------------------------
//
// A block of 32-bit code is translated to 64-bit code: plain instructions as x86_compat_lower gives
// them, and here what has no single 64-bit counterpart: the stack, whose slots are 4 bytes, and
// branches, whose targets are 32-bit and lead to the blocks of 32-bit code (x86_compat_id). The
// guest's registers are rax to rdi with their upper halves zero, RSP its ESP; r8 to r15 belong to
// the translation (the engine keeps the guest's aside, X86ThreadState.compat_high): r8 to r11 hold
// what indirect branches stage (stage_store), r8 to r14 what PUSHA, POPA and the like load first,
// r12 the target of a RET or of an indirect CALL or JMP. Each sequence writes guest memory before
// it moves ESP, so that a fault at its first instruction is precise as it is; a later access of
// guest memory that may fault records where guest ESP is (emit_fixup).

// Emit: <op> r32, [esp + disp8] (op 0x89 stores, 0x8b loads), with a 32-bit address.
static void emit_esp32(X86Emit *e, uint8_t opcode, unsigned reg, int8_t disp) {
    eb(e, 0x67u);
    if (reg >= 8) eb(e, 0x44u);
    eb(e, opcode);
    eb(e, (uint8_t)(0x44u | (reg & 7u) << 3));
    eb(e, 0x24u);
    eb(e, (uint8_t)disp);
}

// Emit: mov dword [esp + disp8], imm32.
static void emit_esp32_imm(X86Emit *e, int8_t disp, uint32_t value) {
    eb(e, 0x67u); eb(e, 0xc7u); eb(e, 0x44u); eb(e, 0x24u); eb(e, (uint8_t)disp);
    eu32(e, value);
}

// Emit: lea esp, [esp + by]: ESP moves, wrapping at 4 GiB, and RSP is its zero extension.
static void emit_move_esp(X86Emit *e, int32_t by) {
    if (!by) return;
    eb(e, 0x67u); eb(e, 0x8du); eb(e, 0xa4u); eb(e, 0x24u);
    eu32(e, (uint32_t)by);
}

// Emit: mov dst32, src32 (registers 0 to 15).
static void emit_mov32(X86Emit *e, unsigned dst, unsigned src) {
    if (dst >= 8 || src >= 8) eb(e, (uint8_t)(0x40u | ((src >> 3) << 2) | (dst >> 3)));
    eb(e, 0x89u);
    eb(e, (uint8_t)(0xc0u | (src & 7u) << 3 | (dst & 7u)));
}

// The exit of a branch of 32-bit code to `eip`.
static uint64_t compat_target(uint64_t eip) { return x86_compat_id(eip); }

// Emits `opcode` (8B loads, 89 stores) between register `reg` (0 to 15) and the memory operand of
// the 32-bit instruction d, lowered to 64-bit code with its fs: or gs: prefix (emit_plain rewrites
// those). Returns 0, or -1 when the instruction has no operand to lower.
static int emit_operand32(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint8_t opcode, unsigned reg,
                          uint64_t guest_next) {
    unsigned char fake[16], lowered[16], bytes[16];
    size_t n = 0;
    if (d->has_fs) fake[n++] = 0x64u;
    if (d->has_gs) fake[n++] = 0x65u;
    fake[n++] = opcode;
    fake[n++] = (uint8_t)((d->modrm & 0xc7u) | (reg & 7u) << 3);
    if (d->has_sib) fake[n++] = d->sib;
    memcpy(fake + n, raw + d->disp_pos, d->disp_size);
    n += d->disp_size;
    X86Decoded fd, ld;
    if (x86_decode_as(fake, n, &fd, x86_decode_mode(d)) || x86_compat_lower(fake, &fd, lowered, &ld)) return -1;
    // REX.R for r8 to r15, right before the opcode.
    size_t m = 0;
    memcpy(bytes, lowered, ld.opcode_pos);
    m = ld.opcode_pos;
    if (reg >= 8) bytes[m++] = 0x44u;
    memcpy(bytes + m, lowered + ld.opcode_pos, ld.len - ld.opcode_pos);
    m += ld.len - ld.opcode_pos;
    X86Decoded bd;
    if (x86_decode_like(bytes, m, &bd, &ld) || bd.len != m) return -1;
    emit_plain(e, bytes, &bd, guest_next);
    return 0;
}

// rax = the identity of the 32-bit target in r12 (x86_compat_id), guest rax in its staging slot.
static void emit_compat_target_r12(X86Emit *e) {
    stage_store(e, 0, STAGE_RAX);
    emit_movabs(e, 0, X86_COMPAT_KEY_BIT);
    eb(e, 0x4au); eb(e, 0x8du); eb(e, 0x04u); eb(e, 0x20u); // lea rax, [rax + r12]
}

// RSP on a slot of the thread state (X86_SCRATCH0, free within a block) for PUSHFQ or POPFQ, with
// the guest's RSP in r9 (on), and back (off): 32-bit code's RFLAGS go through no stack of its own,
// below whose ESP natively nothing is written. Moves and LEA leave RFLAGS alone.
static void emit_rflags_slot(X86Emit *e, int on) {
    if (!on) {
        emit_mov_rr(e, 4, 9);
        return;
    }
    emit_mov_rr(e, 9, 4);
    emit_load_thread_state(e, 10);
    eb(e, 0x49u); eb(e, 0x8du); eb(e, 0x62u); eb(e, (uint8_t)(X86_SCRATCH0 + 8)); // lea rsp, [r10 + disp8]
}

// Emits the 32-bit instruction d of kind `kind` (not plain, nor a system instruction), at `eip`,
// whose successor is at `next`. Returns 1 when it ends the block, 0 when the block goes on.
static int emit_compat(X86Emit *e, const unsigned char *raw, const X86Decoded *d, X86CompatKind kind, uint64_t eip,
                       uint64_t next, DirectExit *exits, size_t *exit_count, uint64_t *return_rip) {
    switch (kind) {
    case X86_COMPAT_PUSH_REG:
        emit_esp32(e, 0x89u, d->map == 0 && d->opcode == 0xffu ? d->modrm & 7u : d->opcode & 7u, -4); // PUSH ESP pushes its value before the push
        emit_move_esp(e, -4);
        return 0;
    case X86_COMPAT_PUSH_IMM: {
        uint32_t value;
        if (d->opcode == 0x6au) value = (uint32_t)(int32_t)(int8_t)raw[d->imm_pos];
        else memcpy(&value, raw + d->imm_pos, 4);
        emit_esp32_imm(e, -4, value);
        emit_move_esp(e, -4);
        return 0;
    }
    case X86_COMPAT_PUSH_MEM:
        if (emit_operand32(e, raw, d, 0x8bu, 8, next)) e->overflow = 1; // r8d = [mem], with the ESP before
        emit_fixup(e, 0);
        emit_esp32(e, 0x89u, 8, -4);
        emit_move_esp(e, -4);
        return 0;
    case X86_COMPAT_POP_REG: {
        unsigned reg = d->map == 0 && d->opcode == 0x8fu ? d->modrm & 7u : d->opcode & 7u;
        emit_esp32(e, 0x8bu, reg, 0);
        if (reg != 4) emit_move_esp(e, 4); // POP ESP: ESP is the value popped
        return 0;
    }
    case X86_COMPAT_POP_MEM:
        // The destination's address counts with ESP after the pop, as the CPU's.
        emit_esp32(e, 0x8bu, 8, 0);
        emit_move_esp(e, 4);
        e->fixup_rsp_bias = -4;
        emit_fixup(e, 0);
        if (emit_operand32(e, raw, d, 0x89u, 8, next)) e->overflow = 1;
        e->fixup_rsp_bias = 0;
        return 0;
    case X86_COMPAT_PUSHA:
        for (unsigned i = 0; i < 8; ++i) {
            if (i) emit_fixup(e, 0);
            emit_esp32(e, 0x89u, i, (int8_t)(-4 * (int)(i + 1))); // EAX ECX EDX EBX ESP EBP ESI EDI
        }
        emit_move_esp(e, -32);
        return 0;
    case X86_COMPAT_POPA: {
        // EDI, ESI, EBP from [esp], [esp + 4], [esp + 8], ESP's slot skipped, then EBX, EDX, ECX,
        // EAX: all into r8 to r14 first, so that a fault leaves every register as it was.
        static const uint8_t regs[7] = {7, 6, 5, 3, 2, 1, 0};
        static const int8_t at[7] = {0, 4, 8, 16, 20, 24, 28};
        for (unsigned i = 0; i < 7; ++i) {
            if (i) emit_fixup(e, 0);
            emit_esp32(e, 0x8bu, 8 + i, at[i]);
        }
        for (unsigned i = 0; i < 7; ++i) emit_mov32(e, regs[i], 8 + i);
        emit_move_esp(e, 32);
        return 0;
    }
    case X86_COMPAT_PUSHF:
        // PUSHFQ, whose 8 bytes would land below the guest's 4, on a slot of the thread state.
        emit_rflags_slot(e, 1);
        eb(e, 0x9cu);              // pushfq
        eb(e, 0x41u); eb(e, 0x58u); // pop r8
        emit_rflags_slot(e, 0);
        emit_fixup(e, 0);
        emit_esp32(e, 0x89u, 8, -4);
        emit_move_esp(e, -4);
        return 0;
    case X86_COMPAT_POPF: {
        emit_esp32(e, 0x8bu, 8, 0);
        // A value with TF or AC goes to the engine (X86_SYSTEM_POPF): translated code never runs
        // with the guest's TF or AC. TEST changes only flags the POPF replaces.
        eb(e, 0x41u); eb(e, 0xf7u); eb(e, 0xc0u); eu32(e, 0x40100u); // test r8d, TF | AC
        eb(e, 0x0fu); eb(e, 0x84u);                                 // jz past the exit
        size_t over = e->len;
        eu32(e, 0);
        emit_trap_exit(e, eip, x86_trap_info_system((unsigned)d->len, X86_SYSTEM_POPF));
        int32_t skip = (int32_t)(e->len - (over + 4));
        memcpy(e->buf + over, &skip, 4);
        emit_move_esp(e, 4);
        e->fixup_rsp_bias = -4;
        emit_fixup(e, 0);
        e->fixup_rsp_bias = 0;
        emit_rflags_slot(e, 1);
        eb(e, 0x41u); eb(e, 0x50u); // push r8
        eb(e, 0x9du);              // popfq
        emit_rflags_slot(e, 0);
        return 0;
    }
    case X86_COMPAT_ENTER: {
        uint16_t size;
        memcpy(&size, raw + d->imm_pos, 2);
        unsigned level = raw[d->imm_pos + 2] & 31u;
        if (level > 1) {
            emit_trap_exit(e, eip, x86_trap_info_system((unsigned)d->len, X86_SYSTEM_COMPAT));
            return 1;
        }
        emit_esp32(e, 0x89u, 5, -4); // push ebp
        emit_move_esp(e, -4);
        if (level == 1) {
            emit_mov32(e, 8, 4);             // the frame
            emit_fixup(e, 4);
            emit_esp32(e, 0x89u, 8, -4);     // push it
            emit_move_esp(e, -4);
            emit_mov32(e, 5, 8);
        } else {
            emit_mov32(e, 5, 4);             // mov ebp, esp
        }
        emit_move_esp(e, -(int32_t)size);
        return 0;
    }
    case X86_COMPAT_LEAVE:
        eb(e, 0x67u); eb(e, 0x44u); eb(e, 0x8bu); eb(e, 0x45u); eb(e, 0x00u); // mov r8d, [ebp]
        eb(e, 0x67u); eb(e, 0x8du); eb(e, 0x65u); eb(e, 0x04u);               // lea esp, [ebp + 4]
        emit_mov32(e, 5, 8);
        return 0;
    case X86_COMPAT_JMP_REL: {
        int32_t rel = d->opcode == 0xebu ? (int8_t)raw[d->imm_pos] : 0;
        if (d->opcode == 0xe9u) memcpy(&rel, raw + d->imm_pos, 4);
        exits[(*exit_count)++] = emit_exit_jmp(e, compat_target(next + (uint64_t)(int64_t)rel));
        return 1;
    }
    case X86_COMPAT_CALL_REL: {
        int32_t rel;
        memcpy(&rel, raw + d->imm_pos, 4);
        emit_esp32_imm(e, -4, (uint32_t)next);
        emit_move_esp(e, -4);
        *return_rip = compat_target(next);
        exits[(*exit_count)++] = emit_exit_jmp(e, compat_target(next + (uint64_t)(int64_t)rel));
        return 1;
    }
    case X86_COMPAT_JCC: {
        uint8_t cc = d->opcode & 0x0fu;
        int32_t rel = d->map == 0 ? (int8_t)raw[d->imm_pos] : 0;
        if (d->map == 1) memcpy(&rel, raw + d->imm_pos, 4);
        uint64_t taken = compat_target(next + (uint64_t)(int64_t)rel);
        if (*exit_count + 3 <= X86_MAX_BLOCK_EXITS) { // a superblock, as for 64-bit code
            exits[(*exit_count)++] = emit_exit_jcc(e, cc, taken);
            return 0;
        }
        eb(e, (uint8_t)(0x70u | (cc ^ 1u)));
        size_t skip = e->len;
        eb(e, 0);
        exits[(*exit_count)++] = emit_exit_jmp(e, taken);
        patch_rel8(e, skip);
        exits[(*exit_count)++] = emit_exit_jmp(e, compat_target(next));
        return 1;
    }
    case X86_COMPAT_LOOP: {
        int64_t rel = (int8_t)raw[d->imm_pos];
        eb(e, 0x67u); // ECX, as the instruction counts in 32-bit code
        eb(e, d->opcode);
        size_t skip = e->len;
        eb(e, 0);
        exits[(*exit_count)++] = emit_exit_jmp(e, compat_target(next));
        patch_rel8(e, skip);
        exits[(*exit_count)++] = emit_exit_jmp(e, compat_target(next + (uint64_t)rel));
        return 1;
    }
    case X86_COMPAT_RET: {
        uint16_t release = 0;
        if (d->opcode == 0xc2u) memcpy(&release, raw + d->imm_pos, 2);
        e->lookup_offset = e->len;
        emit_esp32(e, 0x8bu, 12, 0); // mov r12d, [esp]
        emit_move_esp(e, 4 + (int32_t)release);
        emit_compat_target_r12(e);
        emit_indirect_jump(e, 0, X86_SITE_RET);
        return 1;
    }
    case X86_COMPAT_CALL_RM:
    case X86_COMPAT_JMP_RM: {
        e->lookup_offset = e->len;
        if ((d->modrm >> 6) == 3) emit_mov32(e, 12, d->modrm & 7u);
        else if (emit_operand32(e, raw, d, 0x8bu, 12, next)) e->overflow = 1;
        if (kind == X86_COMPAT_CALL_RM) {
            emit_fixup(e, 0);
            emit_esp32_imm(e, -4, (uint32_t)next);
            emit_move_esp(e, -4);
            *return_rip = compat_target(next);
        }
        emit_compat_target_r12(e);
        emit_indirect_jump(e, 0, kind == X86_COMPAT_CALL_RM ? X86_SITE_CALL : X86_SITE_JMP);
        return 1;
    }
    case X86_COMPAT_VZERO:
        // VEX.128 writes clear their register up to its full width: VMOVAPS xmm, xmm for
        // VZEROUPPER, VXORPS xmm, xmm, xmm for VZEROALL, of xmm0 to xmm7.
        for (unsigned i = 0; i < 8; ++i) {
            eb(e, 0xc5u);
            if (d->vl) {
                eb(e, (uint8_t)(0x80u | (~i & 15u) << 3));
                eb(e, 0x57u);
            } else {
                eb(e, 0xf8u);
                eb(e, 0x28u);
            }
            eb(e, (uint8_t)(0xc0u | i << 3 | i));
        }
        return 0;
    case X86_COMPAT_EMULATED:
        emit_trap_exit(e, eip, x86_trap_info_system((unsigned)d->len, X86_SYSTEM_COMPAT));
        return 1;
    default: // X86_COMPAT_INVALID: SIGILL at the instruction (the boundary is here)
        eb(e, 0x0fu); eb(e, 0x0bu);
        return 1;
    }
}

// For a guest that single-steps (X86TranslateRequest.step): a REP MOVS, STOS, LODS, CMPS or SCAS as
// one iteration, which the CPU traps after: none when (E)CX is 0, else the instruction without its
// REP, (E)CX less one, and an exit to the instruction again while (E)CX is not 0 (and CMPS or
// SCAS's ZF says go on), else to the next. Returns 1 when it emitted it, 0 for another instruction.
static int emit_rep_iteration(X86Emit *e, const unsigned char *raw, const X86Decoded *d, uint64_t g_rip,
                              uint64_t g_next, DirectExit *exits, size_t *exit_count) {
    uint8_t op = d->opcode, rep = 0;
    if (d->has_vex || d->map != 0 || !((op >= 0xa4u && op <= 0xa7u) || (op >= 0xaau && op <= 0xafu))) return 0;
    if (x86_insn_system(d) != X86_SYSTEM_NONE) return 0; // with FS or GS: the engine's
    unsigned char bytes[16], lowered[16], normalized[16];
    size_t n = 0;
    for (size_t i = 0; i < d->len; ++i) {
        if (i < d->prefix_end && (raw[i] == 0xf2u || raw[i] == 0xf3u)) {
            rep = raw[i];
            continue;
        }
        bytes[n++] = raw[i];
    }
    if (!rep) return 0;
    X86Decoded once;
    if (x86_decode_as(bytes, n, &once, x86_decode_mode(d))) return 0;
    assert(once.prefix_end <= once.len && once.len <= n); // the decoder reads no more than it is given
    const unsigned char *code = bytes;
    if (e->compat) {
        X86Decoded lowered_d;
        if (x86_compat_lower(bytes, &once, lowered, &lowered_d)) return 0;
        code = lowered;
        once = lowered_d;
    }
    if (has_fs_gs_prefix(code, &once)) {
        if (drop_segment_overrides(code, &once, normalized)) return 0;
        code = normalized;
    }
    int ecx = e->compat || d->has_67, compare = op == 0xa6u || op == 0xa7u || op == 0xaeu || op == 0xafu;
    if (ecx) eb(e, 0x67u);
    eb(e, 0xe3u); // jrcxz (jecxz) to the next instruction
    size_t none = e->len;
    eb(e, 0);
    emit_plain(e, code, &once, g_next);
    if (!ecx) eb(e, 0x48u);
    eb(e, 0x8du); eb(e, 0x49u); eb(e, 0xffu); // lea (e)cx, [rcx - 1]: RFLAGS stay the instruction's
    size_t stop = 0;
    if (compare) {
        eb(e, rep == 0xf3u ? 0x75u : 0x74u); // REPE ends at NZ, REPNE at Z
        stop = e->len;
        eb(e, 0);
    }
    if (ecx) eb(e, 0x67u);
    eb(e, 0xe3u);
    size_t last = e->len;
    eb(e, 0);
    exits[(*exit_count)++] = emit_exit_jmp(e, e->compat ? compat_target(g_rip) : g_rip);
    patch_rel8(e, none);
    if (stop) patch_rel8(e, stop);
    patch_rel8(e, last);
    exits[(*exit_count)++] = emit_exit_jmp(e, e->compat ? compat_target(g_next) : g_next);
    return 1;
}

int x86_64_translate_block(const X86TranslateRequest *req, X86TranslateResult *out) {
    _Static_assert(X86_MIN_CODE_BYTES > X86_BLOCK_TAIL_BYTES + X86_CHECK_TAIL_BYTES + 4096,
                   "room for a block's instructions and its tail");
    size_t cap = req->max_code_bytes && req->max_code_bytes < X86_MAX_BLOCK_BYTES ? req->max_code_bytes
                                                                                  : X86_MAX_BLOCK_BYTES;
    if (cap < X86_MIN_CODE_BYTES) return -1;
    unsigned char *buf = req->code_buf ? req->code_buf : malloc(cap);
    if (!buf) return -1;

    X86Emit e = {
        .buf = buf, .len = 0, .cap = cap,
        .shadow_base = req->shadow_base,
        .indirect_tramp = req->indirect_tramp,
        .direct_tramp = req->direct_tramp,
        .syscall_tramp = req->syscall_tramp,
        .trap_tramp = req->trap_tramp,
        .learn_tramp = req->learn_tramp,
        .exit_tramp = req->exit_tramp,
        .trap_exit_tramp = req->trap_exit_tramp,
        .table_slot = req->table_slot,
        .shared_cells_slot = req->shared_cells_slot,
        .cell_top = req->cell_top,
        .immutable = req->immutable,
        .ahead_of_time = req->ahead_of_time,
        .window = req->window,
        .window_shift = req->window_shift,
        .position_independent = req->position_independent,
        .window_slot = req->window_slot,
        .frames_on_stack = req->frames_on_stack,
        .vendor_amd = req->vendor_amd,
        .overflow = 0,
        .inline_site = {.narrow = req->guest_rip < X86_INLINE_NARROW_LIMIT},
        .fixups = req->fixups,
        .compat = x86_rip_compat(req->guest_rip),
    };
    // As the guest's CPU decodes: 32-bit code or 64-bit, and AMD's XOP (decode.h).
    unsigned decode_mode = (e.compat ? X86_DECODE_AS_COMPAT : 0u) | (e.vendor_amd ? X86_DECODE_AS_AMD : 0u);
    // Where the guest's bytes are: the block's RIP, or its EIP.
    uint64_t guest_start = x86_rip_address(req->guest_rip);

    // The block's header (shadow_abi.h): its key, then the address of its entry.
    _Static_assert(X86_BLOCK_HEADER_BYTES == 16, "block header");
    eu64(&e, x86_table_key(req->guest_rip));
    eu64(&e, req->shadow_base + X86_BLOCK_HEADER_BYTES);
    // A block that checks its source: its entry jumps to the check (emit_source_check), which
    // comes back here.
    size_t check_entry = e.len;
    size_t max_bytes = req->max_bytes, tail = X86_BLOCK_TAIL_BYTES;
    if (req->check_source) {
        eb(&e, 0xe9u);
        eu32(&e, 0);
        if (max_bytes > X86_CHECK_MAX_GUEST_BYTES) max_bytes = X86_CHECK_MAX_GUEST_BYTES;
        tail += X86_CHECK_TAIL_BYTES;
    }
    if (req->poll_safe_points) emit_safe_point_poll(&e, req->guest_rip);
    size_t boundary_count = 0;

    DirectExit exits[X86_MAX_BLOCK_EXITS];
    size_t exit_count = 0;
    uint64_t return_rip = 0;

    size_t pos = 0;
    size_t insn_count = 0;
    // The guest bytes the translation depends on, which a block that checks its source checks: its
    // instructions', and all the decoder looked at when the first is not one (an instruction is at
    // most 15 bytes: the CPU's SIGILL needs them all as they are).
    size_t source_bytes = 0;
    int terminated = 0;

    size_t max_insns = req->single_instruction ? 1 : X86_MAX_BLOCK_INSNS;
    while (pos < max_bytes && insn_count < max_insns && e.len < cap - tail) {
        if (insn_count > 0 && req->breakpoint_count) {
            uint64_t cur_rip = guest_start + pos;
            int hit_bp = 0;
            for (size_t i = 0; i < req->breakpoint_count; ++i) {
                if (req->breakpoints[i] == cur_rip) { hit_bp = 1; break; }
            }
            if (hit_bp) break;
        }
        X86Decoded d;
        int status = x86_decode_as(req->bytes + pos, max_bytes - pos, &d, decode_mode);
        if (status) {
            // Unrecognized or cut short by the bytes there are: stop block here (if we emitted
            // anything). As the first instruction: longer than 15 bytes (#GP(0)) or cut short (a
            // page fault where the guest's memory cannot be executed), the engine's
            // (X86_SYSTEM_FETCH); invalid, ud2.
            if (insn_count == 0 && (status == X86_DECODE_TOO_LONG || status == X86_DECODE_CUT)) {
                size_t had = max_bytes < 15 ? max_bytes : 15;
                if (req->boundaries) req->boundaries[boundary_count++] = (X86InsnBoundary){0, (uint16_t)e.len};
                emit_trap_exit(&e, guest_start, x86_trap_info_system((unsigned)had, X86_SYSTEM_FETCH));
                pos += had;
                source_bytes = had;
                terminated = 1;
            } else if (insn_count == 0) {
                // SIGILL at the guest instruction, as the CPU would raise it.
                if (req->boundaries) req->boundaries[boundary_count++] = (X86InsnBoundary){0, (uint16_t)e.len};
                eb(&e, 0x0fu); eb(&e, 0x0bu);
                pos += 1;
                source_bytes = max_bytes < 15 ? max_bytes : 15;
                terminated = 1;
            }
            break;
        }
        if (req->boundaries)
            req->boundaries[boundary_count++] = (X86InsnBoundary){(uint16_t)pos, (uint16_t)e.len};
        const unsigned char *raw = req->bytes + pos;
        const X86Decoded guest_d = d; // as the guest encodes it (FOP and FDS: emit_x87_note)
        const unsigned char *guest_raw = raw;
        e.guest_offset = (uint16_t)pos;
        uint64_t g_rip = guest_start + pos;
        uint64_t g_next = e.compat ? (uint32_t)(g_rip + d.len) : g_rip + d.len;
        pos += d.len;
        ++insn_count;
        // A guest that single-steps or has AC set: PUSHF and POPF read and write its TF and AC, which
        // the engine keeps.
        if (req->step && !d.has_vex && d.map == 0 && (d.opcode == 0x9cu || d.opcode == 0x9du)) {
            emit_trap_exit(&e, g_rip, x86_trap_info_system((unsigned)d.len, d.opcode == 0x9cu ? X86_SYSTEM_PUSHF : X86_SYSTEM_POPF));
            terminated = 1;
            break;
        }
        // ... and a REP string instruction traps after each iteration, at itself until the last.
        if (req->step && !e.window && emit_rep_iteration(&e, raw, &d, g_rip, g_next, exits, &exit_count)) {
            terminated = 1;
            break;
        }
        // 32-bit code: what is not plain here (compat.h), the rest lowered to its 64-bit form, which
        // goes on below as 64-bit code does.
        unsigned char lowered[16];
        if (e.compat && e.window) { // 32-bit code has no window mode: SIGILL
            eb(&e, 0x0fu); eb(&e, 0x0bu);
            terminated = 1;
            break;
        }
        if (e.compat) {
            X86SystemOp system = x86_insn_system(&d);
            if (system != X86_SYSTEM_NONE) {
                emit_trap_exit(&e, g_rip, x86_trap_info_system((unsigned)d.len, system));
                terminated = 1;
                break;
            }
            X86CompatKind kind = x86_compat_kind(&d);
            X86Decoded lowered_d;
            if (kind == X86_COMPAT_PLAIN && e.vendor_amd && x86_compat_invalid_on_amd(&d)) kind = X86_COMPAT_INVALID;
            if (kind == X86_COMPAT_PLAIN && x86_compat_lower(raw, &d, lowered, &lowered_d)) kind = X86_COMPAT_INVALID;
            if (kind != X86_COMPAT_PLAIN) {
                // What the guest's CPU lacks raises SIGILL here as below (1c): VZEROUPPER without
                // AVX, XSAVE without XSAVE.
                if (req->isa && req->isa->enforced) {
                    GuestIsaRequirement need = x86_isa_requirement(&d);
                    if (guest_isa_action(req->isa, &need) == GUEST_ISA_FORBID) {
                        emit_trap_exit(&e, g_rip, x86_trap_info(X86_TRAP_ISA_MISSING, (unsigned)(g_next - g_rip), 0, 0));
                        terminated = 1;
                        break;
                    }
                }
                if (emit_compat(&e, raw, &d, kind, g_rip, g_next, exits, &exit_count, &return_rip)) {
                    terminated = 1;
                    break;
                }
                continue;
            }
            raw = lowered;
            d = lowered_d;
        } else {
            X86Decoded lowered_d;
            if (!lower_segment_read(raw, &d, lowered, &lowered_d)) { // MOV r/m, CS or SS: a constant
                raw = lowered;
                d = lowered_d;
            }
        }
        // From here on, d.len is the length of the instruction as translated, which may differ
        // from the guest's (g_next is where the guest's ends).
        unsigned char normalized[16];
        // INT3 (CC) is copied as it is, its segment prefixes too (they do nothing there): its trap is
        // reported after it, which the engine finds only past a translation as long as the guest's
        // instruction (find_instruction).
        int int3 = !d.has_vex && d.map == 0 && d.opcode == 0xccu;
        if (!int3 && has_fs_gs_prefix(raw, &d)) {
            if (drop_segment_overrides(raw, &d, normalized)) {
                e.overflow = 1; // cannot happen: fewer prefixes decode as well
                break;
            }
            raw = normalized;
        }

        // 1. SYSCALL (0F 05) -> ZERO VEH, ZERO Red-Zone touch!
        if (d.map == 1 && d.opcode == 0x05u && !d.has_vex) {
            emit_movabs(&e, 1, g_next);        // rcx = guest RIP + 2
            emit_code_address(&e, 11, e.syscall_tramp); // r11 = trampoline
            eb(&e, 0x41u); eb(&e, 0xffu); eb(&e, 0xe3u); // jmp r11
            terminated = 1;
            break;
        }

        // 1a. A system instruction (insn_policy.h, x86_insn_system): one that would enter the host's
        //     kernel, leave translated code or change the host's state. Never copied: the engine
        //     does what Linux does for it, whatever the policy.
        X86SystemOp system = x86_insn_system(&d);
        if (system != X86_SYSTEM_NONE) {
            emit_trap_exit(&e, g_rip, x86_trap_info_system((unsigned)(g_next - g_rip), system));
            terminated = 1;
            break;
        }

        // 1b. An instruction the policy emulates or forbids: the engine takes over.
        int policed = x86_insn_classify(d.map, d.opcode, d.has_modrm, d.modrm);
        if (policed >= 0 && !d.has_vex && req->insn_actions && req->insn_actions[policed] != X86_INSN_RUN) {
            unsigned width = d.ext & 8u ? X86_TRAP_WIDTH_64 : d.has_66 ? X86_TRAP_WIDTH_16 : X86_TRAP_WIDTH_32;
            unsigned reg = (d.modrm & 7u) | (d.ext & 1u) << 3;
            emit_trap_exit(&e, g_rip, x86_trap_info((unsigned)policed, (unsigned)(g_next - g_rip), reg, width));
            terminated = 1;
            break;
        }

        // 1c. The guest's instruction set (insn_isa.h): what its CPU lacks raises SIGILL, what
        //     only the host lacks goes to the engine's emulation, and LZCNT or TZCNT on a CPU
        //     without them is the older instruction their encoding is.
        if (req->isa && req->isa->enforced) {
            GuestIsaRequirement need = x86_isa_requirement(&d);
            GuestIsaAction action = guest_isa_action(req->isa, &need);
            if (action == GUEST_ISA_FORBID) {
                emit_trap_exit(&e, g_rip, x86_trap_info(X86_TRAP_ISA_MISSING, (unsigned)(g_next - g_rip), 0, 0));
                terminated = 1;
                break;
            }
            if (action != GUEST_ISA_RUN) {
                int emulate = action == GUEST_ISA_EMULATE;
                if (!emit_rewritten(&e, raw, &d, g_next, emulate)) break;
                if (emulate) {
                    unsigned width = d.ext & 8u ? X86_TRAP_WIDTH_64 : d.has_66 ? X86_TRAP_WIDTH_16 : X86_TRAP_WIDTH_32;
                    emit_trap_exit(&e, g_rip, x86_trap_info_op((unsigned)(g_next - g_rip), modrm_reg(&d), width, (X86IsaOp)need.op));
                    terminated = 1;
                    break;
                }
                continue;
            }
        }

        // 1c'. XSAVE's family on a host that runs none (Rosetta 2): the engine stores the image the
        //      guest's CPU would (once 1c let the guest's CPU have the instruction).
        if (req->emulate_xsave && x86_insn_xsave_family(&d)) {
            emit_trap_exit(&e, g_rip, x86_trap_info_system((unsigned)(g_next - g_rip), X86_SYSTEM_XSAVE));
            terminated = 1;
            break;
        }

        // 1d. POPF of a value with TF or AC goes to the engine (X86_SYSTEM_POPF): translated code
        //     never runs with the guest's TF or AC (X86ThreadState.guest_ac). TEST changes only
        //     flags the POPF replaces; a 16-bit POPF's AC is the next word's, a needless exit only.
        if (!e.compat && d.map == 0 && d.opcode == 0x9du && !d.has_vex) {
            eb(&e, 0xf7u); eb(&e, 0x04u); eb(&e, 0x24u); eu32(&e, 0x40100u);           // test dword [rsp], TF | AC
            eb(&e, 0x0fu); eb(&e, 0x84u);                                               // jz past the exit
            size_t over = e.len;
            eu32(&e, 0);
            emit_trap_exit(&e, g_rip, x86_trap_info_system((unsigned)d.len, X86_SYSTEM_POPF));
            int32_t skip = (int32_t)(e.len - (over + 4));
            memcpy(e.buf + over, &skip, 4);
        }

        // 2. Unconditional direct JMP rel8 (EB) / rel32 (E9)
        if (d.map == 0 && (d.opcode == 0xebu || d.opcode == 0xe9u) && !d.has_vex) {
            int64_t rel = d.opcode == 0xebu ? (int8_t)raw[d.imm_pos]
                                            : (int32_t)(raw[d.imm_pos] | ((uint32_t)raw[d.imm_pos + 1] << 8) |
                                                        ((uint32_t)raw[d.imm_pos + 2] << 16) | ((uint32_t)raw[d.imm_pos + 3] << 24));
            exits[exit_count++] = emit_exit_jmp(&e, g_next + (uint64_t)rel);
            terminated = 1;
            break;
        }

        // 3. Direct CALL rel32 (E8)
        if (d.map == 0 && d.opcode == 0xe8u && !d.has_vex) {
            int32_t rel32;
            memcpy(&rel32, raw + d.imm_pos, 4);
            uint64_t target = g_next + (uint64_t)(int64_t)rel32;
            emit_push_guest_ret(&e, g_next);
            return_rip = g_next;
            exits[exit_count++] = emit_exit_jmp(&e, target);
            terminated = 1;
            break;
        }

        // 4. Conditional branch Jcc rel8 (70..7F) / Jcc rel32 (0F 80..8F)
        if (!d.has_vex && ((d.map == 0 && d.opcode >= 0x70u && d.opcode <= 0x7fu) ||
                           (d.map == 1 && d.opcode >= 0x80u && d.opcode <= 0x8fu))) {
            uint8_t cc = d.opcode & 0x0fu;
            int64_t rel;
            if (d.map == 0) rel = (int8_t)raw[d.imm_pos];
            else { int32_t r32; memcpy(&r32, raw + d.imm_pos, 4); rel = r32; }
            uint64_t taken = g_next + (uint64_t)rel;
            // While the block has room for more exits, it goes on with the fallthrough: a `jcc`
            // to the taken exit (a superblock; refactor/perf-shadow.md, step 11).
            if (exit_count + 3 <= X86_MAX_BLOCK_EXITS) {
                exits[exit_count++] = emit_exit_jcc(&e, cc, taken);
                continue;
            }
            // Else the inverted Jcc skips the taken exit's `jmp rel32` to the fallthrough exit:
            eb(&e, (uint8_t)(0x70u | (cc ^ 1u)));
            size_t skip = e.len;
            eb(&e, 0);
            exits[exit_count++] = emit_exit_jmp(&e, taken);
            patch_rel8(&e, skip);
            exits[exit_count++] = emit_exit_jmp(&e, g_next);
            terminated = 1;
            break;
        }

        // 5. LOOP / LOOPE / LOOPNE / JRCXZ (E0..E3)
        if (!d.has_vex && d.map == 0 && d.opcode >= 0xe0u && d.opcode <= 0xe3u) {
            int64_t rel = (int8_t)raw[d.imm_pos];
            uint64_t taken = g_next + (uint64_t)rel;
            // The original opcode, whose rel8 skips the fallthrough exit's `jmp rel32`:
            if (d.has_67) eb(&e, 0x67u);
            eb(&e, d.opcode);
            size_t skip = e.len;
            eb(&e, 0);
            exits[exit_count++] = emit_exit_jmp(&e, g_next);
            patch_rel8(&e, skip);
            exits[exit_count++] = emit_exit_jmp(&e, taken);
            terminated = 1;
            break;
        }

        // 5b. XBEGIN rel32 (C7 F8), or rel16 with 66: a transaction whose abort goes on at the
        //     fallback, a branch target like a Jcc's. Its rel32 points to an exit stub for the
        //     fallback (the stub patches it as the rel32 of a `jmp`, which ends at the same place;
        //     a link never replaces it, since only a `jmp` links). The block ends after it.
        if (!d.has_vex && d.map == 0 && d.opcode == 0xc7u && d.has_modrm && d.modrm == 0xf8u) {
            int64_t rel;
            if (d.imm_size == 2) rel = (int16_t)(raw[d.imm_pos] | raw[d.imm_pos + 1] << 8);
            else { int32_t r32; memcpy(&r32, raw + d.imm_pos, 4); rel = r32; }
            eb(&e, 0xc7u); eb(&e, 0xf8u);
            exits[exit_count++] = (DirectExit){.rel_pos = e.len, .target_rip = g_next + (uint64_t)rel};
            eu32(&e, 0);
            exits[exit_count++] = emit_exit_jmp(&e, g_next);
            terminated = 1;
            break;
        }

        // 6. RET (C3) / RET imm16 (C2)
        if (!d.has_vex && d.map == 0 && (d.opcode == 0xc3u || d.opcode == 0xc2u)) {
            e.lookup_offset = e.len;
            uint16_t pop_extra = 0;
            if (d.opcode == 0xc2u) memcpy(&pop_extra, raw + d.imm_pos, 2);
            if (pop_extra) {
                // pop qword ptr [rsp + pop_extra - 8] (its address counted after the pop), then
                // lea rsp, [rsp + pop_extra - 8]: the return address next to the guest's RSP
                // after the ret, as a plain ret finds it, out of the way of the staging slots
                // below it, which the bytes it pops may hold.
                eb(&e, 0x8fu); eb(&e, 0x84u); eb(&e, 0x24u);
                eu32(&e, (uint32_t)((int32_t)pop_extra - 8));
                emit_move_rsp(&e, (int32_t)pop_extra - 8);
            }
            // RSP goes where emit_indirect_jump wants it, stage_lowering below the guest's after
            // the ret, with the return address and the slots above it all along when the
            // host builds exception frames on the stack; the return address is then
            // stage_lowering - 8 bytes from RSP. A block with inline target sites (inline_sites)
            // compares it with the site's first target in rcx (emit_inline_compare), another looks it
            // up in rax.
            int32_t to_staging = 8 - stage_lowering(&e);
            unsigned reg = inline_sites(&e) ? 1 : 0;
            int32_t slot = stage_slot(&e, inline_sites(&e) ? STAGE_RCX : STAGE_RAX);
            // Reading the return address faults for the ret (a stack the guest unmapped): its
            // register is back from the slot. After a pop_extra the ret's own first instruction
            // has read it already.
            if (to_staging <= 0) {
                emit_move_rsp(&e, to_staging);
                emit_store_rsp(&e, reg, slot);
                if (!pop_extra) fixup_restore(emit_fixup(&e, -to_staging), reg, X86_RESTORE_STACK, slot);
                emit_load_rsp(&e, reg, -to_staging); // the return address
            } else {
                emit_store_rsp(&e, reg, to_staging + slot);
                if (!pop_extra) fixup_restore(emit_fixup(&e, 0), reg, X86_RESTORE_STACK, to_staging + slot);
                emit_load_rsp(&e, reg, 0);
                emit_move_rsp(&e, to_staging);
            }
            if (inline_sites(&e)) {
                emit_inline_compare(&e, X86_SITE_RET);
                emit_inline_lookup(&e, -to_staging, X86_SITE_RET);
            } else {
                emit_indirect_jump(&e, 0, X86_SITE_RET);
            }
            terminated = 1;
            break;
        }

        // 7. Indirect CALL r/m64 (FF /2) / JMP r/m64 (FF /4)
        if (!d.has_vex && d.map == 0 && d.opcode == 0xffu && d.has_modrm) {
            uint8_t ext = (d.modrm >> 3) & 7u;
            if (ext == 2u || ext == 4u) {
                e.lookup_offset = e.len;
                if (ext == 2u) return_rip = g_next;
                emit_indirect_rm(&e, raw, &d, g_next, ext == 2u);
                terminated = 1;
                break;
            }
        }

        // 8. Every other instruction (emit_plain).
        emit_plain(&e, raw, &d, g_next);
        if (e.vendor_amd && changes_x87_pointers(&d)) emit_x87_note(&e, raw, &d, guest_raw, &guest_d, g_rip, g_next);
    }

    if (req->boundaries) req->boundaries[boundary_count++] = (X86InsnBoundary){(uint16_t)pos, (uint16_t)e.len};
    if (!terminated) {
        exits[exit_count++] = emit_exit_jmp(&e, e.compat ? compat_target(guest_start + pos) : req->guest_rip + pos);
    }

    size_t stub_offset = e.len;
    int hit_stub = req->divert || stage_lowering(&e); // emit_hit_stub
    for (size_t i = 0; i < exit_count; ++i)
        emit_direct_exit_stub(&e, exits[i]);
    if (e.has_inline_site) {
        emit_learn_stub(&e);
        if (hit_stub) emit_hit_stub(&e);
    }
    emit_literals(&e);
    size_t check_offset = 0, check_end = 0;
    if (source_bytes < pos) source_bytes = pos;
    if (req->check_source)
        emit_source_check(&e, check_entry, guest_start, req->bytes, source_bytes, &check_offset, &check_end);

    if (e.overflow) {
        if (!req->code_buf) free(buf);
        return -1;
    }

    out->code = buf;
    out->code_bytes = e.len;
    out->guest_bytes = pos;
    out->exit_count = exit_count;
    out->return_rip = return_rip;
    out->cell_count = e.cell_count;
    out->boundary_count = boundary_count;
    out->fixup_count = e.fixup_count;
    out->lookup_offset = e.lookup_offset;
    out->stub_offset = stub_offset;
    out->inline_learn_offset = e.has_inline_site ? e.inline_site.learn_jump : 0;
    out->inline_link_offset = e.has_inline_site ? e.inline_site.link_jump : 0;
    out->inline_hit_stub_offset = e.has_inline_site && hit_stub ? e.inline_site.hit_stub : 0;
    out->check_offset = check_offset;
    out->check_end = check_end;
    for (size_t i = 0; i < exit_count; ++i)
        out->exits[i] = (X86BlockExit){.target_rip = exits[i].target_rip,
                                       .patch_offset = exits[i].rel_pos - X86_BLOCK_HEADER_BYTES,
                                       .patchable = req->immutable};
    return 0;
}
