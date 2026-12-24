#ifndef ELF_RUNTIME_CORE_FS_ISA_ABI_H
#define ELF_RUNTIME_CORE_FS_ISA_ABI_H

// The wire format of /dev/vmia-isa (core/fs/isa_dev.h, refactor/60-native-bridge.md section 4): what
// a guest program and the kernel exchange, little-endian, the same for every guest that opens the
// device. Guest components include this header alone; it includes nothing but <stdint.h>.

#include <stdint.h>

#define VMIA_ISA_DEVICE "/dev/vmia-isa"

enum {
    VMIA_ISA_VERSION = 1,
    VMIA_ISA_AARCH64 = 1u << 0, // vmia_isa_info.isas: AArch64 code runs
};

// The requests, numbered as Linux's _IOC numbers them (type 0xB7).
#define VMIA_ISA_INFO 0x8040B700u  // _IOR(0xB7, 0, struct vmia_isa_info)
#define VMIA_ISA_SETUP 0x4048B701u // _IOW(0xB7, 1, struct vmia_isa_setup)
#define VMIA_ISA_RUN 0xC340B702u   // _IOWR(0xB7, 2, struct vmia_isa_run)

struct vmia_isa_info {
    uint32_t version;          // VMIA_ISA_VERSION
    uint32_t isas;             // VMIA_ISA_*
    uint64_t hwcap, hwcap2;    // AT_HWCAP and AT_HWCAP2 of the AArch64 code: what the translator executes
    uint32_t page_size;        // AT_PAGESZ: the address space's
    uint32_t min_signal_stack; // AT_MINSIGSTKSZ
    uint64_t reserved[4];      // 0
};

struct vmia_isa_setup {
    uint32_t size;       // sizeof(struct vmia_isa_setup)
    uint32_t flags;      // 0
    uint64_t forward[8]; // bit n: AArch64 system call n (0..511) is the caller's to answer (VMIA_ISA_EXIT_SYSCALL)
};

// Why VMIA_ISA_RUN returned 0.
enum {
    VMIA_ISA_EXIT_HVC = 1,     // hvc #imm16: exit_info is imm16, pc the instruction after it
    VMIA_ISA_EXIT_SYSCALL = 2, // svc of a forwarded call: exit_addr is its number (x8), pc after the svc
    // A signal waits for the thread, or the thread was asked out of its code: pc is where it was
    // interrupted (a system call it interrupted starts again or has returned EINTR, as Linux's does).
    // The caller runs the same state again.
    VMIA_ISA_EXIT_SIGNAL = 3,
    // A fault or trap of the instruction at pc: exit_info is the signal's number in its low 16 bits and
    // its si_code in the high 16, exit_addr its si_addr. The signal is the thread's, delivered before
    // the request returns.
    VMIA_ISA_EXIT_FAULT = 4,
};

struct vmia_isa_run {
    uint32_t size;        // sizeof(struct vmia_isa_run)
    uint32_t flags;       // in: 0
    uint32_t exit_reason; // out: VMIA_ISA_EXIT_*
    uint32_t exit_info;   // out
    uint64_t exit_addr;   // out
    uint64_t x[31];       // in, out: x0..x30
    uint64_t sp, pc;
    uint64_t pstate;      // NZCV alone (bits 31..28); every other bit 0
    uint64_t tpidr_el0;
    uint32_t fpcr, fpsr;
    uint64_t reserved;    // 0
    uint8_t v[32][16];    // v0..v31
};

#endif
