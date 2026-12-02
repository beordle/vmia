#ifndef ELF_RUNTIME_VDSO_H
#define ELF_RUNTIME_VDSO_H

#include "guest.h"

int guest_vdso_build(void *page, size_t page_size, GuestMachine machine, uint32_t aarch64_trap);
int guest_vdso_trap(GuestAddress base, GuestMachine machine, uintptr_t pc);
GuestAddress guest_vdso_arm64_sigreturn(GuestAddress base);

#endif
