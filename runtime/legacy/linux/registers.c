#define _GNU_SOURCE
#include "registers.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#if defined(__aarch64__)
#ifndef FPSIMD_MAGIC
#include <asm/sigcontext.h>
#endif

/* Linux may append records for extensions. Header-only SVE/ZA records mean
 * those register files are inactive. Keep anything else out of this format. */
static size_t fpsimd_offset(const mcontext_t *frame) {
    const unsigned char *data = (const unsigned char *)frame->__reserved;
    size_t found = sizeof(frame->__reserved);
    for (size_t offset = 0; offset + sizeof(struct _aarch64_ctx) <= sizeof(frame->__reserved);) {
        struct _aarch64_ctx head;
        memcpy(&head, data + offset, sizeof(head));
        if (!head.magic && !head.size) return found;
        if (head.size < 16 || (head.size & 15) || head.size > sizeof(frame->__reserved) - offset) break;
        switch (head.magic) {
        case FPSIMD_MAGIC:
            if (head.size != sizeof(struct fpsimd_context) || found != sizeof(frame->__reserved))
                return sizeof(frame->__reserved);
            found = offset;
            break;
        case ESR_MAGIC:
            break;
        case SVE_MAGIC:
        case 0x54366345: /* ZA_MAGIC */
            if (head.size != 16) return sizeof(frame->__reserved);
            break;
        case 0x54504902: { /* TPIDR2_MAGIC */
            uint64_t tpidr2;
            memcpy(&tpidr2, data + offset + sizeof(head), sizeof(tpidr2));
            if (head.size != 16 || tpidr2) return sizeof(frame->__reserved);
            break;
        }
        default:
            return sizeof(frame->__reserved);
        }
        offset += head.size;
    }
    return sizeof(frame->__reserved);
}

bool linux_registers_has_mpx(const LinuxGuestRegisters *guest) { (void)guest; return false; }
int linux_registers_require_mpx(void) { return -ENOTSUP; }

int linux_registers_capture(LinuxGuestRegisters *guest, LinuxMpxState *mpx, const ucontext_t *frame, uint64_t tls) {
    (void)mpx;
    const mcontext_t *regs = &frame->uc_mcontext;
    size_t offset = fpsimd_offset(regs);
    if (offset == sizeof(regs->__reserved)) return -ENOTSUP;
    struct fpsimd_context fp;
    memcpy(&fp, (const unsigned char *)regs->__reserved + offset, sizeof(fp));
    memcpy(guest->x, regs->regs, sizeof(guest->x));
    guest->sp = regs->sp;
    guest->pc = regs->pc;
    guest->pstate = regs->pstate;
    guest->tls = tls;
    guest->fpsr = fp.fpsr;
    guest->fpcr = fp.fpcr;
    memcpy(guest->v, fp.vregs, sizeof(guest->v));
    return 0;
}

int linux_registers_resume(const LinuxGuestRegisters *guest, const LinuxMpxState *mpx, ucontext_t *frame) {
    (void)mpx;
    mcontext_t *regs = &frame->uc_mcontext;
    size_t offset = fpsimd_offset(regs);
    if (offset == sizeof(regs->__reserved)) return -ENOTSUP;
    if ((guest->pc & 3) || (guest->pstate & 0x1f) || (guest->sp & 15)) return -EINVAL;
    struct fpsimd_context fp = {.head = {.magic = FPSIMD_MAGIC, .size = sizeof(fp)},
                               .fpsr = guest->fpsr, .fpcr = guest->fpcr};
    memcpy(fp.vregs, guest->v, sizeof(guest->v));
    memcpy((unsigned char *)regs->__reserved + offset, &fp, sizeof(fp));
    memcpy(regs->regs, guest->x, sizeof(guest->x));
    regs->sp = guest->sp;
    regs->pc = guest->pc;
    regs->pstate = guest->pstate;
    return 0;
}

uint64_t linux_registers_sp(const LinuxGuestRegisters *guest) { return guest->sp; }

int linux_registers_clone(ucontext_t *child, const ucontext_t *parent, uint64_t stack) {
    LinuxGuestRegisters registers;
    int error = linux_registers_capture(&registers, NULL, parent, 0);
    if (error) return error;
    registers.x[0] = 0;
    registers.sp = stack;
    return linux_registers_resume(&registers, NULL, child);
}

#elif defined(__x86_64__)

#include <cpuid.h>

static const int gpr_index[X86_GUEST_GPR_COUNT] = {
    [X86_GUEST_RAX] = REG_RAX, [X86_GUEST_RBX] = REG_RBX,
    [X86_GUEST_RCX] = REG_RCX, [X86_GUEST_RDX] = REG_RDX,
    [X86_GUEST_RSI] = REG_RSI, [X86_GUEST_RDI] = REG_RDI,
    [X86_GUEST_RBP] = REG_RBP, [X86_GUEST_RSP] = REG_RSP,
    [X86_GUEST_R8] = REG_R8, [X86_GUEST_R9] = REG_R9,
    [X86_GUEST_R10] = REG_R10, [X86_GUEST_R11] = REG_R11,
    [X86_GUEST_R12] = REG_R12, [X86_GUEST_R13] = REG_R13,
    [X86_GUEST_R14] = REG_R14, [X86_GUEST_R15] = REG_R15,
};

/* Linux's software bytes describe the XSAVE extension to the FXSAVE frame. */
enum {
    XSAVE_MAGIC = 0x46505853, XSAVE_SW_BYTES = 464, XSAVE_AVAILABLE = 472, XSAVE_SIZE = 480,
    XSAVE_HEADER = 512, XSAVE_EXTENDED = 576,
    XSAVE_YMM_INDEX = 2, XSAVE_BNDREGS_INDEX = 3, XSAVE_BNDCSR_INDEX = 4, XSAVE_PKRU_INDEX = 9,
};
static const uint64_t fp_sse = 3;
static const uint64_t ymm_feature = UINT64_C(1) << XSAVE_YMM_INDEX;
static const uint64_t bndregs_feature = UINT64_C(1) << XSAVE_BNDREGS_INDEX;
static const uint64_t bndcsr_feature = UINT64_C(1) << XSAVE_BNDCSR_INDEX;
static const uint64_t pkru_feature = UINT64_C(1) << XSAVE_PKRU_INDEX;

static uint32_t xsave_size(const unsigned char *fp) {
    uint32_t magic, size;
    memcpy(&magic, fp + XSAVE_SW_BYTES, sizeof(magic));
    memcpy(&size, fp + XSAVE_SIZE, sizeof(size));
    /* Linux writes the software bytes for legacy FXSAVE frames, too. */
    return magic == XSAVE_MAGIC && size >= XSAVE_EXTENDED ? size : 0;
}

static unsigned xsave_offset(const unsigned char *fp, uint32_t frame_size, unsigned index, size_t size) {
    uint64_t available;
    memcpy(&available, fp + XSAVE_AVAILABLE, sizeof(available));
    unsigned bytes, offset, ecx, edx;
    if (!(available & (UINT64_C(1) << index)) ||
        !__get_cpuid_count(0xd, index, &bytes, &offset, &ecx, &edx) || offset < XSAVE_EXTENDED ||
        bytes < size || offset > frame_size || bytes > frame_size - offset) return 0;
    return offset;
}

bool linux_registers_has_mpx(const LinuxGuestRegisters *guest) {
    return (guest->fp_features & (bndregs_feature | bndcsr_feature)) != 0;
}

int linux_registers_require_mpx(void) {
    unsigned a, b, c, d;
    if (!__get_cpuid_count(7, 0, &a, &b, &c, &d) || !(b & (1u << 14))) {
        fputs("vmia: restore MPX registers: target CPU lacks MPX support\n", stderr);
        return -ENOTSUP;
    }
    if (__get_cpuid(1, &a, &b, &c, &d) && (c & bit_OSXSAVE)) {
        __asm__ volatile("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
        if ((a & (bndregs_feature | bndcsr_feature)) == (bndregs_feature | bndcsr_feature)) return 0;
    }
    fputs("vmia: restore MPX registers: target kernel has not enabled MPX XSAVE state\n", stderr);
    return -ENOTSUP;
}

static int capture_mpx(uint64_t *features, const unsigned char *fp, uint32_t frame_size,
                       unsigned index, void *state, size_t size) {
    uint64_t flag = UINT64_C(1) << index;
    if (!(*features & flag)) return 0;
    unsigned offset = xsave_offset(fp, frame_size, index, size);
    if (!offset) return -ENOTSUP;
    const unsigned char initial[sizeof(((LinuxMpxState *)0)->bounds)] = {0};
    if (!memcmp(fp + offset, initial, size)) *features &= ~flag;
    else memcpy(state, fp + offset, size);
    return 0;
}

int linux_registers_capture(LinuxGuestRegisters *guest, LinuxMpxState *mpx, const ucontext_t *frame, uint64_t tls) {
    const mcontext_t *regs = &frame->uc_mcontext;
    const unsigned char *fp = (const unsigned char *)regs->fpregs;
    if (!fp) return -ENOTSUP;
    uint32_t frame_size = xsave_size(fp);
    guest->fp_features = fp_sse;
    if (frame_size) memcpy(&guest->fp_features, fp + XSAVE_HEADER, sizeof(guest->fp_features));
    if (guest->fp_features & ~(fp_sse | ymm_feature | bndregs_feature | bndcsr_feature | pkru_feature))
        return -ENOTSUP;
    *mpx = (LinuxMpxState){0};
    // Hosts may mark initial components present. Zero components need no disk record.
    if (capture_mpx(&guest->fp_features, fp, frame_size, XSAVE_BNDREGS_INDEX,
                    mpx->bounds, sizeof(mpx->bounds)) ||
        capture_mpx(&guest->fp_features, fp, frame_size, XSAVE_BNDCSR_INDEX,
                    mpx->csr, sizeof(mpx->csr))) return -ENOTSUP;
    if (guest->fp_features & ymm_feature) {
        unsigned offset = xsave_offset(fp, frame_size, XSAVE_YMM_INDEX, sizeof(guest->ymm_high));
        if (!offset) return -ENOTSUP;
        memcpy(guest->ymm_high, fp + offset, sizeof(guest->ymm_high));
    }
    if (guest->fp_features & pkru_feature) {
        unsigned offset = xsave_offset(fp, frame_size, XSAVE_PKRU_INDEX, sizeof(guest->pkru));
        if (!offset) return -ENOTSUP;
        memcpy(&guest->pkru, fp + offset, sizeof(guest->pkru));
    }
    memcpy(guest->fp, fp, sizeof(guest->fp));
    for (size_t i = 0; i < X86_GUEST_GPR_COUNT; ++i) guest->gpr[i] = regs->gregs[gpr_index[i]];
    guest->pc = regs->gregs[REG_RIP];
    guest->flags = regs->gregs[REG_EFL];
    guest->tls = tls;
    return 0;
}

int linux_registers_resume(const LinuxGuestRegisters *guest, const LinuxMpxState *mpx, ucontext_t *frame) {
    mcontext_t *regs = &frame->uc_mcontext;
    unsigned char *fp = (unsigned char *)regs->fpregs;
    if (!fp || guest->fp_features & ~(fp_sse | ymm_feature | bndregs_feature | bndcsr_feature | pkru_feature))
        return -ENOTSUP;
    uint32_t frame_size = xsave_size(fp);
    if (frame_size) {
        if (guest->fp_features & ymm_feature) {
            unsigned offset = xsave_offset(fp, frame_size, XSAVE_YMM_INDEX, sizeof(guest->ymm_high));
            if (!offset) return -ENOTSUP;
            memcpy(fp + offset, guest->ymm_high, sizeof(guest->ymm_high));
        }
        if (guest->fp_features & pkru_feature) {
            unsigned offset = xsave_offset(fp, frame_size, XSAVE_PKRU_INDEX, sizeof(guest->pkru));
            if (!offset) return -ENOTSUP;
            memcpy(fp + offset, &guest->pkru, sizeof(guest->pkru));
        }
        if (guest->fp_features & bndregs_feature) {
            unsigned offset = xsave_offset(fp, frame_size, XSAVE_BNDREGS_INDEX, sizeof(mpx->bounds));
            if (!offset) return -ENOTSUP;
            memcpy(fp + offset, mpx->bounds, sizeof(mpx->bounds));
        }
        if (guest->fp_features & bndcsr_feature) {
            unsigned offset = xsave_offset(fp, frame_size, XSAVE_BNDCSR_INDEX, sizeof(mpx->csr));
            if (!offset) return -ENOTSUP;
            memcpy(fp + offset, mpx->csr, sizeof(mpx->csr));
        }
        memcpy(fp + XSAVE_HEADER, &guest->fp_features, sizeof(guest->fp_features));
    } else if (guest->fp_features != fp_sse) return -ENOTSUP;
    memcpy(fp, guest->fp, sizeof(guest->fp));
    for (size_t i = 0; i < X86_GUEST_GPR_COUNT; ++i) regs->gregs[gpr_index[i]] = guest->gpr[i];
    regs->gregs[REG_RIP] = guest->pc;
    regs->gregs[REG_EFL] = guest->flags;
    return 0;
}

uint64_t linux_registers_sp(const LinuxGuestRegisters *guest) { return guest->gpr[X86_GUEST_RSP]; }

int linux_registers_clone(ucontext_t *child, const ucontext_t *parent, uint64_t stack) {
    const mcontext_t *source = &parent->uc_mcontext;
    mcontext_t *target = &child->uc_mcontext;
    const unsigned char *source_fp = (const unsigned char *)source->fpregs;
    unsigned char *target_fp = (unsigned char *)target->fpregs;
    if (!source_fp || !target_fp) return -ENOTSUP;

    // This is a same-host thread start. Preserve native XSAVE components
    // while keeping the child's own kernel-provided frame metadata.
    uint32_t source_size = xsave_size(source_fp), target_size = xsave_size(target_fp);
    if (source_size > target_size) return -ENOTSUP;
    if (source_size) {
        uint64_t features, available;
        memcpy(&features, source_fp + XSAVE_HEADER, sizeof(features));
        memcpy(&available, target_fp + XSAVE_AVAILABLE, sizeof(available));
        if (features & ~available) return -ENOTSUP;
    }
    memcpy(target_fp, source_fp, XSAVE_SW_BYTES);
    if (target_size) {
        memset(target_fp + XSAVE_HEADER, 0, target_size - XSAVE_HEADER);
        if (source_size)
            memcpy(target_fp + XSAVE_HEADER, source_fp + XSAVE_HEADER, source_size - XSAVE_HEADER);
        else
            memcpy(target_fp + XSAVE_HEADER, &fp_sse, sizeof(fp_sse));
    }
    for (size_t i = 0; i < X86_GUEST_GPR_COUNT; ++i) target->gregs[gpr_index[i]] = source->gregs[gpr_index[i]];
    target->gregs[REG_RIP] = source->gregs[REG_RIP];
    target->gregs[REG_EFL] = source->gregs[REG_EFL];
    target->gregs[REG_RAX] = 0;
    target->gregs[REG_RSP] = stack;
    return 0;
}

#endif
