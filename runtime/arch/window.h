#ifndef ELF_RUNTIME_ARCH_WINDOW_H
#define ELF_RUNTIME_ARCH_WINDOW_H

// Guest windows (refactor/22-single-process.md): how a guest process that is one of several in a
// host process sees its memory, the same for every guest architecture. Each translator has a mode
// that emits code for it (arch/x86_64/window.h, X86TranslateRequest.window; arch/aarch64 to come);
// the engines and the hosts convert between the two kinds of address with what is here.
//
// The contract:
//   - The guest process's memory is a window of the host's address space: guest address g is host
//     address base + g, for g in [0, size). The window's base is aligned to GUEST_WINDOW_ALIGN.
//   - Every guest pointer the guest can see holds a guest address: in its registers, in its memory,
//     in what the kernel (core/) hands it. Translated code adds the base where it accesses memory.
//   - The stack pointer register is the exception: while translated code runs it holds the host
//     address of the guest's stack pointer, so that pushes, pops, calls, returns and the engines'
//     own slots below it, and every access based on it, go as they are. Where the guest reads it as
//     a value, it gets the guest address; where it sets it from one, the register gets the host
//     address. Outside translated code (a thread's saved state, GuestContext, a signal frame) it is
//     the guest's, like every other register: the engines convert as a thread leaves and enters.
//   - A translation made for a window is made for that mode only: what the translators emit
//     without it is the same, byte for byte (tests/arch/*/test_digest.c).

#include <stdint.h>

// The windows' alignment: a base has none of the bits a guest address of a window uses, and none of
// those a mask that aligns a stack clears (and rsp, -16).
#define GUEST_WINDOW_ALIGN (UINT64_C(1) << 32)

typedef struct {
    uintptr_t base; // 0: no window, guest addresses are host addresses
    uint64_t size;
} GuestWindow;

static inline uintptr_t guest_window_host(const GuestWindow *window, uint64_t guest) { return window->base + guest; }
static inline uint64_t guest_window_guest(const GuestWindow *window, uintptr_t host) { return host - window->base; }

#endif
