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

enum { LINUX_XSAVE_LIMIT = 65536 };
enum { LINUX_ARCH_GET_XCOMP_SUPP = 0x1021, LINUX_ARCH_GET_XCOMP_PERM = 0x1022,
       LINUX_ARCH_REQ_XCOMP_PERM = 0x1023 };

typedef struct {
    uint64_t permissions;
    uint32_t size, reserved;
    unsigned char *data;
} LinuxXsaveState;

void linux_xsave_clear(LinuxXsaveState *state);
int linux_xsave_prepare(const LinuxGuestRegisters *guest, const LinuxXsaveState *state);
void linux_xsave_prepare_thread(const LinuxGuestRegisters *guest, const ucontext_t *parent);
int linux_registers_capture(LinuxGuestRegisters *guest, LinuxXsaveState *state,
                            const ucontext_t *frame, uint64_t tls);
int linux_registers_resume(const LinuxGuestRegisters *guest, const LinuxXsaveState *state, ucontext_t *frame);
uint64_t linux_registers_sp(const LinuxGuestRegisters *guest);
int linux_registers_clone(ucontext_t *child, const ucontext_t *parent, uint64_t stack);

#endif
