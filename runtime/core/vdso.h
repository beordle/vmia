#ifndef ELF_RUNTIME_VDSO_H
#define ELF_RUNTIME_VDSO_H

#include "guest.h"

enum {
    VDSO_VVAR_OFFSET = 0x800,
    VDSO_CLOCK_SHIFT = 24,
};

// The data page the guest's fast clock_gettime reads, at VDSO_VVAR_OFFSET. Guest-visible, and in
// every snapshot as the guest's memory: frozen. It has no version yet (refactor/90-known-defects.md).
typedef struct {
    uint32_t seq;
    uint32_t enabled;
    uint64_t mult;
    uint64_t shift;
    uint64_t mono_base_cnt;
    uint64_t mono_base_ns;
    int64_t  rt_offset_ns;
    uint64_t freq_hz;
    uint64_t reserved;
} VdsoClockData;

_Static_assert(sizeof(VdsoClockData) == 64, "VdsoClockData layout");

// `trap` is the instruction the stubs use to enter the kernel. AArch64: the instruction word
// (svc #0 is 0xd4000001; engines may use their own trap). x86-64: GUEST_VDSO_X86_SYSCALL or
// GUEST_VDSO_X86_UD2 (the two opcode bytes, first byte in the low bits).
enum { GUEST_VDSO_X86_SYSCALL = 0x050f, GUEST_VDSO_X86_UD2 = 0x0b0f };
int guest_vdso_build(void *page, size_t page_size, GuestMachine machine, uint32_t trap);
// The vDSO page guest_vdso_build built at guest address `base` as a code image (core/guest.h),
// with its functions as entries, for engines that translate ahead of time. Its entries may be
// NULL (none); free them with guest_code_image_release.
void guest_vdso_code_image(GuestAddress base, size_t page_size, GuestCodeImage *out);
// The data page of the fast clock_gettime (aarch64): the counter `base_cnt` at `freq_hz` was read
// at the host's monotonic time `mono_ns` and realtime `rt_ns`. The page shows the guest's clocks
// (core/clock.h).
void guest_vdso_set_clock(void *page, uint64_t freq_hz, uint64_t base_cnt,
                          uint64_t mono_ns, uint64_t rt_ns);
int guest_vdso_trap(GuestAddress base, GuestMachine machine, uintptr_t pc);
GuestAddress guest_vdso_arm64_sigreturn(GuestAddress base);

#endif
