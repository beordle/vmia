#ifndef ELF_RUNTIME_ARCH_GUEST_STORE_H
#define ELF_RUNTIME_ARCH_GUEST_STORE_H

// A store that faulted on a write-watched page, as the engine replays it (engine/shadow/watch.h):
// where it writes, how many bytes, which, and how the thread goes on after it. Each guest
// architecture decodes its own (arch/x86_64/store_decode.h, arch/aarch64/store_decode.h) from the
// host instruction that faulted, which is translated code, and the registers it ran with. Every
// address here is the host's.

#include <stdint.h>

enum { ARCH_STORE_MAX = 32 }; // the widest store decoded: AArch64's STP of two Q registers

typedef struct {
    uint64_t address;
    uint32_t size;   // bytes, 1 to ARCH_STORE_MAX
    uint32_t length; // of the instruction, in bytes: the thread goes on that far after it
    unsigned char bytes[ARCH_STORE_MAX];
    // An instruction that also writes a register (AArch64's pre- and post-indexed forms): its
    // number (31: the stack pointer), or -1; and the value it gets.
    int writeback;
    uint64_t writeback_value;
} ArchStore;

#endif
