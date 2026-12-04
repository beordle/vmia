#ifndef VMIA_LINUX_REGISTERS_H
#define VMIA_LINUX_REGISTERS_H

#include "../arch/guest_registers.h"

#include <stdbool.h>
#include <ucontext.h>

#if defined(__aarch64__)
typedef AArch64GuestRegisters LinuxGuestRegisters;
#elif defined(__x86_64__)
typedef X86GuestRegisters LinuxGuestRegisters;
#endif

typedef struct {
    uint64_t bounds[4][2], csr[2]; // BNDCFGU, BNDSTATUS
} LinuxMpxState;

bool linux_registers_has_mpx(const LinuxGuestRegisters *guest);
int linux_registers_require_mpx(void);
int linux_registers_capture(LinuxGuestRegisters *guest, LinuxMpxState *mpx,
                            const ucontext_t *frame, uint64_t tls);
int linux_registers_resume(const LinuxGuestRegisters *guest, const LinuxMpxState *mpx, ucontext_t *frame);
uint64_t linux_registers_sp(const LinuxGuestRegisters *guest);
int linux_registers_clone(ucontext_t *child, const ucontext_t *parent, uint64_t stack);

#endif
