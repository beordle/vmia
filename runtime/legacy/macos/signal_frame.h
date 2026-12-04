#ifndef ELF_RUNTIME_SIGNAL_FRAME_H
#define ELF_RUNTIME_SIGNAL_FRAME_H

#include "darwin_guest.h"
#include "../core/signal.h"
#include <sys/ucontext.h>

int darwin_signal_on_altstack(uint64_t sp, const LinuxStackT *altstack);
int darwin_signal_enter_ex(const GuestMemory *memory, _STRUCT_MCONTEXT64 *state, uint64_t x18,
                           int number, const LinuxSigAction *action, uint64_t previous_mask,
                           GuestAddress restorer, const LinuxSignalfdSiginfo *siginfo,
                           const LinuxStackT *altstack);
int darwin_signal_enter(const GuestMemory *memory, _STRUCT_MCONTEXT64 *state, uint64_t x18,
                        int number, const LinuxSigAction *action, uint64_t previous_mask,
                        GuestAddress restorer);
int darwin_signal_return(const GuestMemory *memory, _STRUCT_MCONTEXT64 *state,
                         uint64_t *x18, uint64_t *mask);
void darwin_signal_reset_cookies(void);

#endif
