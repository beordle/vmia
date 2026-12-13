#ifndef ELF_RUNTIME_ABI_SIGNAL_LAYOUT_H
#define ELF_RUNTIME_ABI_SIGNAL_LAYOUT_H

// The signal frame of a guest's CPU: what Linux puts on the stack for a handler on a CPU of the
// guest's model (abi/cpu_model.h), and the most that can take (AT_MINSIGSTKSZ). It is derived from
// the model and nothing else, the same model that CPUID, XGETBV, AT_HWCAP and the ID registers
// show, so a frame never names a register the guest was told it does not have, and a guest moved
// to another host (a snapshot) finds its frames as they were:
//
//   x86-64   the fpstate is an FXSAVE image on a CPU without XSAVE (x86-64-v1, v2); with XSAVE, an
//            XSAVE image of the components the model's XCR0 enables, at the offsets CPUID 0xd shows
//            the guest (guest_cpu_x86_xstate), its size and features in sw_reserved, and
//            FP_XSTATE_MAGIC2 after it. AMX's tile data is left out, as Linux leaves it out until a
//            process asks for it (it never can here). AT_MINSIGSTKSZ is Linux's worst case for
//            that area (arch/x86/kernel/signal.c, init_sigframe_size).
//   aarch64  __reserved holds fpsimd_context, esr_context after a fault, and the terminator. No
//            model has SVE or SME (the translator does not carry them), so there is never an
//            sve_context, za_context or extra_context. AT_MINSIGSTKSZ is Linux's
//            (arch/arm64/kernel/signal.c, minsigstksz_setup).
//
// abi/<arch>/signal_frame.c lays frames out from it; core/ keeps one per process
// (KernelProcess.signal_layout, kernel_signal_set_cpu); guest_cpu_auxv puts min_stack in the
// auxiliary vector.

#include "cpu_model.h"

#include <stdint.h>

// The sizes of Linux's frame structures the layout depends on. abi/<arch>/signal_frame.c checks
// its own structures against them.
enum {
    GUEST_X86_RT_SIGFRAME_BYTES = 440, // struct rt_sigframe
    GUEST_X86_FPSTATE_ALIGN = 64,      // where the fpstate starts: XSAVE needs it
    GUEST_X86_MAGIC2_BYTES = 4,        // FP_XSTATE_MAGIC2, after an XSAVE image
    GUEST_AARCH64_RT_SIGFRAME_BYTES = 4688,
    GUEST_AARCH64_RESERVED_OFFSET = 592, // uc.uc_mcontext.__reserved, in struct rt_sigframe
    GUEST_AARCH64_RESERVED_BYTES = 4096,
    GUEST_AARCH64_FPSIMD_BYTES = 528, // struct fpsimd_context
    GUEST_AARCH64_ESR_BYTES = 16,     // struct esr_context
    GUEST_AARCH64_RECORD_HEAD_BYTES = 16, // struct _aarch64_ctx, rounded as records are: the terminator
    GUEST_AARCH64_FRAME_RECORD_BYTES = 16, // the frame record above the frame (x29, x30)
};

typedef struct GuestSignalLayout {
    uint16_t machine;   // GuestMachine; 0: not set
    uint32_t min_stack; // AT_MINSIGSTKSZ: the most stack a frame takes, alignment included
    // x86-64: the fpstate that sigcontext.fpstate points at. `features` is what its sw_reserved
    // bytes name (xfeatures): the components the image holds and sigreturn restores; 0 means an
    // FXSAVE image (no XSAVE, no sw_reserved bytes). `size` is its xstate_size: the image, without
    // the FP_XSTATE_MAGIC2 after it. Offsets are the guest's (CPUID 0xd), not the host's.
    GuestX86Xstate xstate;
    // x86-64: the frame's FOP, FIP and FDP are 0 unless FSW.ES is set, as the XSAVE of an AMD CPU
    // leaves them (GuestCpuModel.vendor; refactor/37-ir.md, 11.6).
    uint8_t x87_pointers_on_error;
} GuestSignalLayout;

// The frame layout of a guest shown `model`. Returns 0, or -1 for a model whose frame this cannot
// describe (*out is then the architecture's smallest).
int guest_signal_layout(const GuestCpuModel *model, GuestSignalLayout *out);

// x86-64: the bytes the frame sets aside for the fpstate: the image, and FP_XSTATE_MAGIC2 after an
// XSAVE one.
static inline uint32_t guest_signal_x86_fpstate_bytes(const GuestSignalLayout *layout) {
    return layout->xstate.size + (layout->xstate.features ? GUEST_X86_MAGIC2_BYTES : 0);
}

#endif
