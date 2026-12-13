#ifndef ELF_RUNTIME_ABI_X86_64_UNMAP_EXIT_H
#define ELF_RUNTIME_ABI_X86_64_UNMAP_EXIT_H

#include "context.h"
#include "core/guest.h"

// Whether munmap ends the thread: musl's __unmapself unmaps the thread's own stack, then calls
// exit(0) without touching it. The thread ends here instead of going back to the guest: an
// engine that runs anything on the guest's stack on the way (a safe point that a kick or a signal
// stops it at) would fault on the unmapped stack. As host/win32/shadow_x86_64.c does.
static inline int x86_unmap_exits_thread(const GuestMemory *memory, const GuestSyscall *call) {
    static const unsigned char tail[] = {0x48, 0x31, 0xff, 0xb8, 0x3c, 0, 0, 0, 0x0f, 0x05};
    size_t mask = memory->page_size - 1;
    size_t size = (call->args[1] + mask) & ~mask;
    uint64_t rip = call->regs->rip;
    return call->regs->rsp - call->args[0] < size &&
           guest_memory_piece_prefix(memory, (GuestAddress){rip}, sizeof(tail), GUEST_READ | GUEST_EXEC) == sizeof(tail) &&
           !memcmp(guest_memory_data(memory, rip), tail, sizeof(tail));
}

#endif
