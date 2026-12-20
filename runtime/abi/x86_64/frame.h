#ifndef ELF_RUNTIME_ABI_X86_64_FRAME_H
#define ELF_RUNTIME_ABI_X86_64_FRAME_H

// What x86-64's two Linux ABIs share (abi/guest_abi.h): the 64-bit one (signal_frame.c) and IA-32's
// (ia32.c), whose frames hold the same fpstate image, a 64-bit kernel's XSAVE (or FXSAVE) of the
// guest's CPU model, and whose registers are the same GuestContext.

#include "context.h"
#include "../guest_abi.h"

GuestContext *guest_x86_context_save(const GuestContext *regs);
void guest_x86_context_load(GuestContext *regs, const GuestContext *saved);
// The fpstate image of `regs` as a frame holds it, guest_signal_x86_fpstate_bytes(layout) bytes.
void guest_x86_fpstate_image(const GuestSignalLayout *layout, const GuestContext *regs, unsigned char *image);
// The processor's initial floating-point state, which a handler starts with.
void guest_x86_fpstate_init(GuestContext *regs);
// sigreturn's: the image at guest address `fpstate` back into `regs`. 0 or -EFAULT.
int guest_x86_fpstate_restore(const GuestMemory *memory, const GuestSignalLayout *layout, GuestContext *regs,
                              uint64_t fpstate);
size_t guest_x86_xstate_regset_get(const GuestContext *regs, const GuestSignalLayout *layout, void *out,
                                   size_t capacity);
int guest_x86_xstate_regset_set(GuestContext *regs, const GuestSignalLayout *layout, const void *in, size_t size);
size_t guest_x86_context_encode(const GuestContext *regs, unsigned char *out, size_t capacity);
int guest_x86_context_decode(GuestContext *regs, const unsigned char *in, size_t size);

#endif
