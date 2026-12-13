// The signal frame of a guest's CPU model (signal_layout.h).

#include "signal_layout.h"

#include <string.h>

static uint32_t round_up(uint32_t value, uint32_t alignment) { return (value + alignment - 1) / alignment * alignment; }

// Linux's x86 max_frame_size (arch/x86/kernel/signal.c, init_sigframe_size): the largest frame
// structure of any ABI a 64-bit kernel serves (struct sigframe_ia32, 736 bytes), alignment
// padding for it (FRAME_ALIGNMENT - 1) and for the fpstate (63), and the fpstate with every user
// component XCR0 enables, the dynamic ones too, its FP_XSTATE_MAGIC2 and the fsave header that
// 32-bit frames put before it (fpu__get_fpstate_size), rounded up to FRAME_ALIGNMENT.
enum { X86_IA32_SIGFRAME_BYTES = 736, X86_FRAME_ALIGN = 16, X86_FREGS_BYTES = 112 };

static void x86_layout(const GuestCpuModel *model, GuestSignalLayout *out) {
    GuestX86Xstate all;
    guest_cpu_x86_xstate(model, &all);
    uint32_t fpu = all.size + (all.features ? GUEST_X86_MAGIC2_BYTES : 0) + X86_FREGS_BYTES;
    out->min_stack = round_up(X86_IA32_SIGFRAME_BYTES + (X86_FRAME_ALIGN - 1) + fpu + (GUEST_X86_FPSTATE_ALIGN - 1),
                              X86_FRAME_ALIGN);
    // A frame holds what a process has without asking: AMX's tile data only after
    // arch_prctl(ARCH_REQ_XCOMP_PERM), which no guest can make.
    out->xstate = all;
    out->x87_pointers_on_error = guest_cpu_vendor(model) == GUEST_CPU_VENDOR_AMD;
    GuestX86Xstate *frame = &out->xstate;
    if (frame->features >> GUEST_X86_XTILEDATA & 1) {
        frame->features &= ~(UINT64_C(1) << GUEST_X86_XTILEDATA);
        frame->offset[GUEST_X86_XTILEDATA] = frame->bytes[GUEST_X86_XTILEDATA] = 0;
        frame->size = GUEST_X86_XSTATE_LEGACY + GUEST_X86_XSTATE_HEADER;
        for (unsigned c = 2; c < GUEST_X86_XSTATE_COMPONENTS; ++c)
            if (frame->features >> c & 1 && frame->offset[c] + frame->bytes[c] > frame->size)
                frame->size = frame->offset[c] + frame->bytes[c];
    }
}

// Linux's arm64 signal_minsigstksz (arch/arm64/kernel/signal.c, minsigstksz_setup): the frame with
// every record a CPU of the model can need (setup_sigframe_layout with add_all: fpsimd_context,
// esr_context and the terminator; sve_context, za_context and the rest only with SVE, SME and
// later extensions), at least struct rt_sigframe (sigframe_size), the frame record above it, and
// 16 bytes of alignment.
static int aarch64_layout(const GuestCpuModel *model, GuestSignalLayout *out) {
    uint32_t used = GUEST_AARCH64_RESERVED_OFFSET + GUEST_AARCH64_FPSIMD_BYTES + GUEST_AARCH64_ESR_BYTES +
                    GUEST_AARCH64_RECORD_HEAD_BYTES;
    uint32_t frame = round_up(used > GUEST_AARCH64_RT_SIGFRAME_BYTES ? used : GUEST_AARCH64_RT_SIGFRAME_BYTES, 16);
    out->min_stack = frame + round_up(GUEST_AARCH64_FRAME_RECORD_BYTES, 16) + 16;
    // The frame of a CPU with SVE or SME has records the engines cannot fill: the translator does
    // not carry those extensions, so no model it makes has them (arch/aarch64/insn_isa.c).
    static const GuestCpuFeature scalable[] = {GUEST_A64_SVE, GUEST_A64_SVE2, GUEST_A64_SME, GUEST_A64_SME2};
    for (size_t i = 0; i < sizeof(scalable) / sizeof(scalable[0]); ++i)
        if (guest_cpu_words_have(model->words, scalable[i])) return -1;
    return 0;
}

int guest_signal_layout(const GuestCpuModel *model, GuestSignalLayout *out) {
    memset(out, 0, sizeof(*out));
    out->machine = model->machine;
    switch (model->machine) {
    case GUEST_X86_64: x86_layout(model, out); return 0;
    case GUEST_AARCH64: return aarch64_layout(model, out);
    default: return -1;
    }
}
