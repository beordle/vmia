#ifndef VMIA_LINUX_REGISTERS_H
#define VMIA_LINUX_REGISTERS_H

#include "../arch/guest_registers.h"

#include <ucontext.h>

#if defined(__aarch64__)
typedef AArch64GuestRegisters LinuxGuestRegisters;
#elif defined(__x86_64__)
typedef X86GuestRegisters LinuxGuestRegisters;
#endif

int linux_registers_capture(LinuxGuestRegisters *guest, const ucontext_t *frame, uint64_t tls);
int linux_registers_resume(const LinuxGuestRegisters *guest, ucontext_t *frame);
uint64_t linux_registers_sp(const LinuxGuestRegisters *guest);
int linux_registers_clone(ucontext_t *child, const ucontext_t *parent, uint64_t stack);

#endif
