#ifndef VMIA_ABI_DARWIN_SIGNAL_H
#define VMIA_ABI_DARWIN_SIGNAL_H

#include "abi/guest_abi.h"
#include "core/guest.h"

#include <stdint.h>

// Portable XNU ARM64 signal frame codec (ucontext_t + siginfo_t + mcontext64).
// Shared by macOS and non-macOS workers without depending on host OS headers.
int darwin_arm64_signal_frame_push(const GuestMemory *memory, GuestContext *regs,
                                   const KernelSignalDelivery *d, uint32_t darwin_saved_mask,
                                   int darwin_signo, int32_t darwin_status);

int darwin_arm64_signal_frame_pop(const GuestMemory *memory, GuestContext *regs,
                                  uint64_t ucontext_addr, uint32_t *out_darwin_sigmask);

// Pack GuestContext into XNU ARM_THREAD_STATE64 (68 natural_t words).
void darwin_arm64_thread_state_from_regs(const GuestContext *regs, uint32_t out[68]);

#endif
