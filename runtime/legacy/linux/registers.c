#define _GNU_SOURCE
#include "registers.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <string.h>

void linux_xsave_clear(LinuxXsaveState *state) {
    free(state->data);
    *state = (LinuxXsaveState){0};
}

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

int linux_xsave_prepare(const LinuxGuestRegisters *guest, const LinuxXsaveState *state) {
    (void)guest;
    return state->size || state->permissions || state->reserved ? -EINVAL : 0;
}

void linux_xsave_prepare_thread(const LinuxGuestRegisters *guest, const ucontext_t *parent) {
    (void)guest;
    (void)parent;
}

int linux_registers_capture(LinuxGuestRegisters *guest, LinuxXsaveState *state, const ucontext_t *frame, uint64_t tls) {
    (void)state;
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

int linux_registers_resume(const LinuxGuestRegisters *guest, const LinuxXsaveState *state, ucontext_t *frame) {
    (void)state;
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
    XSAVE_BNDREGS_INDEX = 3, XSAVE_BNDCSR_INDEX = 4, XSAVE_TILEDATA_INDEX = 18,
};
static const uint64_t fp_sse = 3;
static const uint64_t tiledata_feature = UINT64_C(1) << XSAVE_TILEDATA_INDEX;

static void activate_tiledata(void) {
    // The first hardware use expands the current task's kernel fpstate.
    // A process-wide permission alone does not grow its signal frame.
    _Alignas(64) const unsigned char config[64] = {[0] = 1, [16] = 64, [48] = 1};
    __asm__ volatile("ldtilecfg (%0)\n\ttilezero %%tmm0\n\ttilerelease" : : "r"(config) : "memory");
}

static uint32_t xsave_size(const unsigned char *fp) {
    uint32_t magic, size;
    memcpy(&magic, fp + XSAVE_SW_BYTES, sizeof(magic));
    memcpy(&size, fp + XSAVE_SIZE, sizeof(size));
    /* Linux writes the software bytes for legacy FXSAVE frames, too. */
    return magic == XSAVE_MAGIC && size >= XSAVE_EXTENDED ? size : 0;
}

void linux_xsave_prepare_thread(const LinuxGuestRegisters *guest, const ucontext_t *parent) {
    uint64_t features = guest ? guest->fp_features : 0;
    if (parent) {
        const unsigned char *fp = (const unsigned char *)parent->uc_mcontext.fpregs;
        // Cloning copies the parent's frame, which may stay expanded after TILERELEASE.
        if (fp && xsave_size(fp)) memcpy(&features, fp + XSAVE_AVAILABLE, sizeof(features));
    }
    if (features & tiledata_feature) activate_tiledata();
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

// The disk stream is sorted by component index. It contains no host offsets.
typedef struct { uint32_t index, size; } XsaveComponent;

static bool component_layout(unsigned index, unsigned *size, unsigned *offset) {
    unsigned ecx, edx;
    return __get_cpuid_count(0xd, index, size, offset, &ecx, &edx) && *size &&
           *offset >= XSAVE_EXTENDED && !(ecx & 1); // XCR0 user state only
}

static int process_xsave(const LinuxGuestRegisters *guest, const LinuxXsaveState *state,
                         unsigned char *fp, uint32_t frame_size) {
    size_t cursor = 0;
    uint64_t components = guest->fp_features & ~fp_sse;
    while (components) {
        unsigned index = __builtin_ctzll(components);
        components &= components - 1;
        XsaveComponent record;
        if (state->size - cursor < sizeof(record)) return -EINVAL;
        memcpy(&record, state->data + cursor, sizeof(record));
        cursor += sizeof(record);
        if (record.index != index || !record.size || record.size > state->size - cursor) return -EINVAL;
        unsigned size, offset;
        if (!component_layout(index, &size, &offset) || size != record.size) {
            fprintf(stderr, "vmia: restore XSAVE component %u: incompatible CPU component width\n", index);
            return -ENOTSUP;
        }
        if (fp) {
            offset = xsave_offset(fp, frame_size, index, record.size);
            if (!offset) {
                fprintf(stderr, "vmia: restore XSAVE component %u: unavailable in target kernel signal frame\n", index);
                return -ENOTSUP;
            }
            memcpy(fp + offset, state->data + cursor, record.size);
        }
        cursor += record.size;
    }
    return cursor == state->size ? 0 : -EINVAL;
}

int linux_xsave_prepare(const LinuxGuestRegisters *guest, const LinuxXsaveState *state) {
    if (state->reserved || state->size > LINUX_XSAVE_LIMIT || (state->size && !state->data) ||
        state->permissions & ~tiledata_feature) return -EINVAL;
    uint64_t required = (guest->fp_features & ~fp_sse) | state->permissions;
    if (!required) return state->size ? -EINVAL : 0;
    unsigned a, b, c, d;
    if (!__get_cpuid_count(0xd, 0, &a, &b, &c, &d) || required & ~((uint64_t)d << 32 | a)) {
        fputs("vmia: restore XSAVE: target CPU lacks required components\n", stderr);
        return -ENOTSUP;
    }
    if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & bit_OSXSAVE)) a = d = 0;
    else __asm__ volatile("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
    if (required & ~((uint64_t)d << 32 | a)) {
        fputs("vmia: restore XSAVE: target kernel has not enabled required components\n", stderr);
        return -ENOTSUP;
    }
    int error = process_xsave(guest, state, NULL, 0);
    if (error) return error;
    // Linux grants AMX permissions per process and can expand signal frames on demand.
    if ((required & tiledata_feature) && syscall(SYS_arch_prctl, LINUX_ARCH_REQ_XCOMP_PERM, XSAVE_TILEDATA_INDEX)) {
        int error = errno;
        fprintf(stderr, "vmia: restore XSAVE: target kernel denied AMX state permission: %s\n", strerror(error));
        return -error;
    }
    return 0;
}

int linux_registers_capture(LinuxGuestRegisters *guest, LinuxXsaveState *state, const ucontext_t *frame, uint64_t tls) {
    const mcontext_t *regs = &frame->uc_mcontext;
    const unsigned char *fp = (const unsigned char *)regs->fpregs;
    if (!fp) return -ENOTSUP;
    uint32_t frame_size = xsave_size(fp);
    guest->fp_features = fp_sse;
    if (frame_size) {
        uint64_t compacted;
        memcpy(&guest->fp_features, fp + XSAVE_HEADER, sizeof(guest->fp_features));
        memcpy(&compacted, fp + XSAVE_HEADER + 8, sizeof(compacted));
        if (compacted) return -ENOTSUP;
    }
    uint64_t permissions = 0;
    if (frame_size && syscall(SYS_arch_prctl, LINUX_ARCH_GET_XCOMP_PERM, &permissions)) permissions = 0;
    size_t length = 0;
    unsigned offsets[64] = {0}, sizes[64] = {0};
    uint64_t components = guest->fp_features & ~fp_sse;
    while (components) {
        unsigned index = __builtin_ctzll(components);
        components &= components - 1;
        unsigned size, offset;
        if (!component_layout(index, &size, &offset) || !(offset = xsave_offset(fp, frame_size, index, size)))
            return -ENOTSUP;
        // Linux can mark default MPX state present. Ignore only these known zero defaults.
        const unsigned char initial[64] = {0};
        size_t meaningful = index == XSAVE_BNDREGS_INDEX ? 64 : index == XSAVE_BNDCSR_INDEX ? 16 : 0;
        if (meaningful && size >= meaningful && !memcmp(fp + offset, initial, meaningful)) {
            guest->fp_features &= ~(UINT64_C(1) << index);
            continue;
        }
        if (size > LINUX_XSAVE_LIMIT - sizeof(XsaveComponent) ||
            length > LINUX_XSAVE_LIMIT - sizeof(XsaveComponent) - size) return -E2BIG;
        offsets[index] = offset;
        sizes[index] = size;
        length += sizeof(XsaveComponent) + size;
    }
    unsigned char *bytes = length ? malloc(length) : NULL;
    if (length && !bytes) return -ENOMEM;
    size_t cursor = 0;
    components = guest->fp_features & ~fp_sse;
    while (components) {
        unsigned index = __builtin_ctzll(components);
        components &= components - 1;
        XsaveComponent record = {index, sizes[index]};
        memcpy(bytes + cursor, &record, sizeof(record));
        cursor += sizeof(record);
        memcpy(bytes + cursor, fp + offsets[index], record.size);
        cursor += record.size;
    }
    linux_xsave_clear(state);
    *state = (LinuxXsaveState){.permissions = permissions & tiledata_feature, .size = (uint32_t)length, .data = bytes};
    memcpy(guest->fp, fp, sizeof(guest->fp));
    for (size_t i = 0; i < X86_GUEST_GPR_COUNT; ++i) guest->gpr[i] = regs->gregs[gpr_index[i]];
    guest->pc = regs->gregs[REG_RIP];
    guest->flags = regs->gregs[REG_EFL];
    guest->tls = tls;
    return 0;
}

int linux_registers_resume(const LinuxGuestRegisters *guest, const LinuxXsaveState *state, ucontext_t *frame) {
    mcontext_t *regs = &frame->uc_mcontext;
    unsigned char *fp = (unsigned char *)regs->fpregs;
    if (!fp) return -ENOTSUP;
    uint32_t frame_size = xsave_size(fp);
    if (frame_size) {
        int error = process_xsave(guest, state, fp, frame_size);
        if (error) return error;
        memcpy(fp + XSAVE_HEADER, &guest->fp_features, sizeof(guest->fp_features));
    } else if (guest->fp_features != fp_sse || state->size) return -ENOTSUP;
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
