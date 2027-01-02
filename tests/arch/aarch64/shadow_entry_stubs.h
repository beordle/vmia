// What arch/aarch64/shadow_entry.S defines, for the translator tests that tests/arch/run.sh links
// with the host's C compiler and without the assembly: the emitter takes these addresses, the
// tests never run the code behind them. Include it in exactly one unit of a test program.
#ifndef VMIA_TESTS_AARCH64_SHADOW_ENTRY_STUBS_H
#define VMIA_TESTS_AARCH64_SHADOW_ENTRY_STUBS_H

#include <stdlib.h>

const unsigned char aarch64_shadow_bank_indirect[1], aarch64_shadow_bank_direct[1], aarch64_shadow_bank_hit[1],
    aarch64_shadow_bank_miss[1], aarch64_shadow_bank_fast_ret[1], aarch64_shadow_bank_indirect_end[1];
void aarch64_shadow_dispatch_indirect(void) { abort(); }
void aarch64_shadow_direct_trampoline(void) { abort(); }
void aarch64_shadow_learn_trampoline(void) { abort(); }
void aarch64_shadow_syscall_trampoline(void) { abort(); }
void aarch64_shadow_trap_trampoline(void) { abort(); }

#endif
