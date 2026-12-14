// The x87 pointers of an AMD guest as the shadow engine's exit stub saves them (shadow_entry.S,
// x86_save_vector, through x86_64_shadow_save_vector; runtime/refactor/37-ir.md, 11.6).
//
// An AMD CPU keeps FOP, FIP and FDP only until the host kernel saves its registers: its XSAVES
// (another thread runs on the CPU) and XSAVE (a signal frame) store none while FSW.ES is clear, and
// XRSTORS and sigreturn's XRSTOR load those zeros back. Measured on the CI's AMD EPYC 9754 (Zen 4c,
// Linux 6.8): a native `fild; sched_yield() to another process on the same CPU; fnstenv` gives
// FIP, FOP and FDP 0 every time. So while a guest's thread runs translated code its pointers may be
// gone from the CPU at any moment, and the exit stub must not read them back (it did, with FNSTENV:
// compat_fuzz's smc set under load lost one case's pointers in about 1 run in 100). It takes those
// the image held when the thread entered, and those translated code noted since (x87_note).
//
// Here the loss is made on purpose: the CPU is loaded with the guest's x87 registers and no
// pointers, as the kernel's XRSTORS leaves an AMD CPU after a context switch, and the image and the
// note hold what the guest's are. Runs on any x86-64 host (on Intel's too, whose XRSTOR loads the
// zeros as well): the exit's result must not depend on the CPU's pointers.

#include "../../core/check.h"
#include "arch/x86_64/shadow_emit.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// What shadow_entry.S calls besides x86_save_vector: never reached here.
uintptr_t x86_64_shadow_resolve_indirect(X86ThreadState *state, uint64_t guest_rip) {
    (void)state, (void)guest_rip;
    abort();
}
uintptr_t x86_64_shadow_resolve_direct(X86ThreadState *state, uintptr_t patch_site, uint64_t target_rip) {
    (void)state, (void)patch_site, (void)target_rip;
    abort();
}
uintptr_t x86_64_shadow_resolve_learn(X86ThreadState *state, uintptr_t learn_jump, uintptr_t link_jump,
                                      uint64_t target_rip) {
    (void)state, (void)learn_jump, (void)link_jump, (void)target_rip;
    abort();
}
uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip) {
    (void)state, (void)next_rip;
    abort();
}
uintptr_t x86_64_shadow_handle_trap(X86ThreadState *state, uint64_t guest_rip, uint64_t info) {
    (void)state, (void)guest_rip, (void)info;
    abort();
}
uintptr_t x86_64_shadow_safe_point(X86ThreadState *state) {
    (void)state;
    abort();
}

static X86ThreadState state;
static _Alignas(64) unsigned char cpu[X86_XSAVE_BYTES];
static const int32_t one = 1;

enum { FOP = 6, FIP = 8, FDP = 16, FSW = 2, BV = 512, X87 = 1, SSE = 2 };

static void put16(unsigned char *at, uint16_t v) { memcpy(at, &v, 2); }
static void put64(unsigned char *at, uint64_t v) { memcpy(at, &v, 8); }
static uint16_t get16(const unsigned char *at) {
    uint16_t v;
    memcpy(&v, at, 2);
    return v;
}
static uint64_t get64(const unsigned char *at) {
    uint64_t v;
    memcpy(&v, at, 8);
    return v;
}

// The image the thread entered with: x87 in use (one value on the stack) with the given pointers
// and FSW.ES, or x87 initial (XSTATE_BV bit 0 clear) with `initial`.
static void entered_with(int initial, int es, uint16_t fop, uint64_t fip, uint64_t fdp) {
    unsigned char *image = x86_xsave_area(&state);
    memset(image, 0, X86_XSAVE_BYTES);
    __asm__ volatile("fninit\n\tfildl %1\n\txsave64 %0\n\tfninit"
                     : "=m"(*(unsigned char(*)[X86_XSAVE_BYTES])image)
                     : "m"(one), "a"(X87 | SSE), "d"(0)
                     : "memory", "st");
    if (es) put16(image + FSW, (uint16_t)(get16(image + FSW) | 0x81)), put16(image, (uint16_t)(get16(image) & ~1u));
    put16(image + FOP, fop), put64(image + FIP, fip), put64(image + FDP, fdp);
    if (initial) image[BV] &= (unsigned char)~X87;
}

// The CPU as an AMD host's kernel leaves it: the guest's x87 registers, its pointers 0 (or, with
// ES set, those of `es_fip`, which the kernel keeps), then the exit.
static void lose_and_exit(int es, uint64_t es_fip, int xsaveopt) {
    memcpy(cpu, x86_xsave_area(&state), X86_XSAVE_BYTES);
    cpu[BV] |= X87;
    // ES follows from an exception flag whose mask is clear: an invalid operation (IE), unmasked.
    if (es) put16(cpu + FSW, (uint16_t)(get16(cpu + FSW) | 0x81)), put16(cpu, (uint16_t)(get16(cpu) & ~1u));
    put16(cpu + FOP, es ? 0x1d9 : 0), put64(cpu + FIP, es ? es_fip : 0), put64(cpu + FDP, 0);
    state.use_xsaveopt = (uint32_t)xsaveopt;
    state.vector_live = 1;
    // Only the x87 component: the C code in between does not touch it.
    __asm__ volatile("xrstor64 %0" : : "m"(*(unsigned char(*)[X86_XSAVE_BYTES])cpu), "a"(X87), "d"(0) : "memory", "st");
    x86_64_shadow_save_vector(&state);
    __asm__ volatile("fninit" ::: "st");
}

static void note(int fip_set, uint16_t fop, uint64_t fip, int fdp_set, uint64_t fdp) {
    memset(state.x87_note, 0, sizeof state.x87_note);
    state.x87_note[X86_X87_NOTE_FIP_SET] = (unsigned char)fip_set;
    put16(state.x87_note + X86_X87_NOTE_FOP, fop);
    put64(state.x87_note + X86_X87_NOTE_FIP, fip);
    state.x87_note[X86_X87_NOTE_FDP_SET] = (unsigned char)fdp_set;
    put64(state.x87_note + X86_X87_NOTE_FDP, fdp);
}

static void expect(uint16_t fop, uint64_t fip, uint64_t fdp, const char *what, int xsaveopt) {
    const unsigned char *image = x86_xsave_area(&state);
    if (get16(image + FOP) != fop || get64(image + FIP) != fip || get64(image + FDP) != fdp) {
        fprintf(stderr, "%s (%s): fop %#x fip %#llx fdp %#llx, expected fop %#x fip %#llx fdp %#llx\n", what,
                xsaveopt ? "XSAVEOPT" : "XSAVE", get16(image + FOP), (unsigned long long)get64(image + FIP),
                (unsigned long long)get64(image + FDP), fop, (unsigned long long)fip, (unsigned long long)fdp);
        ++check_failures;
    }
    CHECK(!state.x87_note[X86_X87_NOTE_FIP_SET] && !state.x87_note[X86_X87_NOTE_FDP_SET]);
    CHECK(state.vector_live == 0);
}

int main(void) {
    unsigned a, b, c, d;
    __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(c & 1u << 27)) { // OSXSAVE
        printf("skipped: no XSAVE enabled\n");
        return 0;
    }
    state.xsave_mask = X87 | SSE;
    state.x87_capture = 1;
    for (int xsaveopt = 0; xsaveopt < 2; ++xsaveopt) {
        // Nothing noted since the thread entered: the pointers it entered with.
        entered_with(0, 0, 0x305, 0x200080ab, 0x34001008);
        note(0, 0, 0, 0, 0);
        lose_and_exit(0, 0, xsaveopt);
        expect(0x305, 0x200080ab, 0x34001008, "nothing noted", xsaveopt);
        // An x87 instruction with a memory operand since: the note's.
        entered_with(0, 0, 0x305, 0x200080ab, 0x34001008);
        note(1, 0x15b, 0x401010, 1, 0x7fff1000);
        lose_and_exit(0, 0, xsaveopt);
        expect(0x15b, 0x401010, 0x7fff1000, "noted", xsaveopt);
        // One without (FADD ST0, ST0): FIP and FOP noted, FDP the entry's.
        entered_with(0, 0, 0x305, 0x200080ab, 0x34001008);
        note(1, 0x5c0, 0x401020, 0, 0);
        lose_and_exit(0, 0, xsaveopt);
        expect(0x5c0, 0x401020, 0x34001008, "FDP not noted", xsaveopt);
        // Entered with x87 initial: no pointers, whatever the image's stale bytes say.
        entered_with(1, 0, 0x305, 0x200080ab, 0x34001008);
        note(0, 0, 0, 0, 0);
        lose_and_exit(0, 0, xsaveopt);
        expect(0, 0, 0, "entered initial", xsaveopt);
        // With FSW.ES set the CPU's XSAVE stores them: the CPU's.
        entered_with(0, 1, 0x305, 0x200080ab, 0x34001008);
        note(1, 0x15b, 0x401010, 1, 0x7fff1000);
        lose_and_exit(1, 0x401030, xsaveopt);
        expect(0x1d9, 0x401030, 0, "ES set", xsaveopt);
    }
    // An Intel guest's (x87_capture 0): the CPU's, as they are.
    state.x87_capture = 0;
    entered_with(0, 0, 0x305, 0x200080ab, 0x34001008);
    note(0, 0, 0, 0, 0);
    lose_and_exit(0, 0, 0);
    expect(0, 0, 0, "Intel guest", 0);
    return check_result();
}
