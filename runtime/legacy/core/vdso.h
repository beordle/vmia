#ifndef ELF_RUNTIME_VDSO_H
#define ELF_RUNTIME_VDSO_H

#include "guest.h"

enum {
    VDSO_VVAR_OFFSET = 0x800,
    VDSO_CLOCK_SHIFT = 24,
};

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

int guest_vdso_build(void *page, size_t page_size, GuestMachine machine, uint32_t aarch64_trap);
void guest_vdso_set_clock(void *page, uint64_t freq_hz, uint64_t base_cnt,
                          uint64_t mono_ns, uint64_t rt_ns);
int guest_vdso_trap(GuestAddress base, GuestMachine machine, uintptr_t pc);
GuestAddress guest_vdso_arm64_sigreturn(GuestAddress base);

#endif
