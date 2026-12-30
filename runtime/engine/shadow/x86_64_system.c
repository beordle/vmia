// The system instructions (arch/x86_64/insn_policy.h, x86_insn_system): the ways out of
// translated code other than SYSCALL, into the host's kernel or the host's thread state, which the
// translator never copies. Each does here what Linux does for a 64-bit process, on the guest's
// registers and through the guest's memory map, so that the same instruction gives the same result
// on every host and never reaches the host's kernel or the engine's own state
// (refactor/05-engine.md, "Isolation"):
//
//   INT n        n = 3: SIGTRAP; n = 4: SIGSEGV, both reported after the instruction (their IDT gates
//                are open to user mode); n = 0x80: Linux i386 set_thread_area when the backend
//                has compatibility mode, -ENOSYS for other i386 calls. Any other n: SIGSEGV
//                (#GP), at the instruction, whose error code names the IDT entry. INT1 (ICEBP):
//                SIGTRAP (TRAP_BRKPT) after it, si_addr the next instruction. Their other prefixes
//                do nothing.
//   LOCK         before any of these: SIGILL (#UD) at the instruction, before anything else.
//   an instruction the CPU cannot fetch (X86_SYSTEM_FETCH), read again here, up to 15 bytes of
//                executable memory: longer than 15 bytes, SIGSEGV (#GP, error code 0) at the
//                instruction, whatever it is; cut short, SIGSEGV (#PF) at the first byte that
//                cannot be executed, SEGV_MAPERR or SEGV_ACCERR as Linux finds the memory there.
//   SYSENTER     SIGSEGV at the instruction, as on a kernel without IA32 emulation (Intel), and
//                SYSEXIT, SYSRET (privileged): the same.
//   far CALL, far JMP, RETF, IRET
//                to Linux's user code segments: a branch through the corresponding backend.
//                Unsupported selectors raise SIGSEGV (#GP). A host can report an unsupported
//                compatibility-mode transition with an explicit diagnostic.
//   MOV segment, POP FS/GS, LFS, LGS
//                read or update Linux user selectors, including guest TLS descriptors for FS and
//                GS. The host's FS and GS stay assigned to the worker and engine.
//   RDFSBASE, WRFSBASE, RDGSBASE, WRGSBASE
//                on the guest's own bases, as on a Linux that has enabled FSGSBASE for user space
//                (guest_cpu_auxv, AT_HWCAP2), whatever the host has; SIGILL (#UD) when the guest's CPU
//                model has none, and in 32-bit code.
//   RDPKRU, WRPKRU
//                on the guest's own PKRU (X86ThreadState.pkru) when its CPU model has PKU, SIGILL
//                (#UD) otherwise. The host's PKRU is never the guest's.
//   XRSTOR       done here without PKRU in the components it loads, with the faults the CPU checks
//                for first raised as the guest's.
//
// Faults on guest memory are SIGSEGV at the instruction, with Linux's si_code and si_addr.

#include "x86_64_internal.h"
#include "../../core/guest.h"
#include "../../core/linux_errno.h"
#include "../../arch/x86_64/bcd.h"
#include "../../arch/x86_64/compat.h"
#include "../../abi/guest_abi.h"
#include "../../abi/x86_64/user_desc.h"

#include <string.h>

enum {
    LINUX_SIGILL = 4,
    LINUX_SIGTRAP = 5,
    LINUX_SIGSEGV = 11,
    LINUX_ILL_ILLOPN = 2,
    LINUX_TRAP_BRKPT = 1,
    LINUX_SEGV_MAPERR = 1,
    LINUX_SEGV_ACCERR = 2,
    // Linux's GDT for user space (arch/x86/include/asm/segment.h): selectors with RPL 3.
    USER32_CS = X86_USER32_CS,
    USER_DS = X86_USER_DS,
    USER_CS = X86_USER_CS,
    CPUNODE = 0x7b, // the per-CPU segment vgetcpu reads with LSL; a data segment
    // RFLAGS bits a 64-bit process changes with IRET or POPF: CF PF AF ZF SF DF OF NT AC ID. TF is
    // the engine's (it drops the guest's), the rest the kernel's.
    USER_FLAGS = 0x244dd5,
    RFLAGS_TF = 0x100,
    RFLAGS_AC = 0x40000,
    RFLAGS_RF = 0x10000,
    RFLAGS_VM = 0x20000,
    XSTATE_PKRU = 1 << 9,
};

typedef struct {
    X86ThreadState *state;
    uint64_t rip, next;
    X86Decoded d;
    unsigned char raw[16];
} Insn;

static void raise_at(Insn *insn, int signal, int32_t code, uint64_t address, int after) {
    insn->state->saved_rip = after ? insn->next : insn->rip;
    x86_shadow_raise(insn->state, (X86ShadowSignal){.signal = signal, .code = code, .address = address});
}

// #OF (INTO, INT 4) and #BR (BOUND): SIGSEGV, as Linux sends them (do_trap), with their own vector
// in the signal frame's trapno.
enum { TRAP_OF = 4, TRAP_BR = 5 };
static void raise_trap(Insn *insn, uint32_t trapno, int after) {
    insn->state->saved_rip = after ? insn->next : insn->rip;
    x86_shadow_raise(insn->state, (X86ShadowSignal){.signal = LINUX_SIGSEGV, .code = LINUX_SI_KERNEL,
                                                    .has_trap = 1, .trapno = trapno});
}

// #GP, and #UD: what Linux sends for them.
static void general_protection(Insn *insn) { raise_at(insn, LINUX_SIGSEGV, LINUX_SI_KERNEL, 0, 0); }
static void invalid_opcode(Insn *insn) { raise_at(insn, LINUX_SIGILL, LINUX_ILL_ILLOPN, insn->rip, 0); }

// #GP with the error code `error` in the signal frame, at the instruction.
static void general_protection_error(Insn *insn, uint32_t error) {
    insn->state->saved_rip = insn->rip;
    x86_shadow_raise(insn->state, (X86ShadowSignal){.signal = LINUX_SIGSEGV, .code = LINUX_SI_KERNEL,
                                                    .has_trap = 1, .trapno = 13, .error = error});
}

// #GP for a selector the instruction may not load: its error code is the selector without its RPL.
static void selector_fault(Insn *insn, uint16_t selector) { general_protection_error(insn, selector & 0xfffcu); }

static void invalid_code_selector(Insn *insn, uint16_t selector) {
    const X86ShadowHost *host = x86_shadow_host(insn->state);
    if (selector == USER32_CS && host->unsupported_compat_mode)
        host->unsupported_compat_mode(insn->rip);
    selector_fault(insn, selector);
}

// Linux's user code segments, at RPL 3: 64-bit code, and 32-bit code, which the engine translates
// (arch/x86_64/compat.h) or the host's compatibility CPU runs (X86ShadowHost.run_compat).
static int valid_code_selector(uint16_t selector) { return selector == USER_CS || selector == USER32_CS; }

static int in_compat(const X86ThreadState *state) { return state->segment_selectors[1] == USER32_CS; }

// A stack address of the thread: 32-bit code's wraps at 4 GiB.
static uint64_t stack_address(const X86ThreadState *state, uint64_t rsp) {
    return in_compat(state) ? (uint32_t)rsp : rsp;
}

// Has the thread go on at cs:rip after a far branch. Entering 32-bit code, the guest's r8 to r15
// wait in compat_high (its translation uses the registers) and the other registers keep their low
// halves, which is all 32-bit code sees of them; leaving it, r8 to r15 are back.
static void set_code_segment(X86ThreadState *state, uint16_t cs, uint64_t rip) {
    int was = in_compat(state), will = cs == USER32_CS;
    if (!was && will) {
        memcpy(state->compat_high, &state->saved_r8, sizeof(state->compat_high));
        // Each by name: walking a pointer from saved_rax would leave the one field it points into.
        uint64_t *const low[] = {&state->saved_rax, &state->saved_rcx, &state->saved_rdx, &state->saved_rbx,
                                 &state->saved_rsp, &state->saved_rbp, &state->saved_rsi, &state->saved_rdi};
        for (size_t i = 0; i < sizeof(low) / sizeof(low[0]); ++i) *low[i] = (uint32_t)*low[i];
    } else if (was && !will) {
        memcpy(&state->saved_r8, state->compat_high, sizeof(state->compat_high));
    }
    state->segment_selectors[1] = cs;
    state->saved_rip = will ? (uint32_t)rip : rip;
}

static void lock_memory(const X86ThreadState *state) {
    const X86ShadowHost *host = x86_shadow_host(state);
    if (host->lock_memory) host->lock_memory(host->context);
}
static void unlock_memory(const X86ThreadState *state) {
    const X86ShadowHost *host = x86_shadow_host(state);
    if (host->unlock_memory) host->unlock_memory(host->context);
}

// Copies `size` bytes of guest memory at `address` to `buffer`, or from it (ACCESS_WRITE), as the CPU
// accesses them for the instruction. ACCESS_UPDATE reads what the instruction then writes: to the CPU a
// write. On a fault, raises SIGSEGV for it and returns -1.
enum { ACCESS_READ, ACCESS_WRITE, ACCESS_UPDATE };
static int access_guest(Insn *insn, uint64_t address, void *buffer, size_t size, int access) {
    const GuestMemory *memory = x86_shadow_host(insn->state)->memory;
    lock_memory(insn->state);
    size_t done = guest_memory_piece_prefix(memory, (GuestAddress){address}, size,
                                            access == ACCESS_READ ? GUEST_READ : GUEST_WRITE);
    if (done == size) {
        if (access == ACCESS_WRITE) guest_memory_write(memory, address, buffer, size);
        else guest_memory_read(memory, address, buffer, size);
    }
    X86ShadowSignal fault = {0};
    if (done < size) fault = x86_shadow_page_fault(memory, address + done, access == ACCESS_READ ? 0 : X86_PF_WRITE);
    unlock_memory(insn->state);
    if (done == size) return 0;
    insn->state->saved_rip = insn->rip;
    x86_shadow_raise(insn->state, fault);
    return -1;
}

static int read_guest(Insn *insn, uint64_t address, void *out, size_t size) {
    return access_guest(insn, address, out, size, ACCESS_READ);
}

// A value of `width` bytes (2, 4 or 8) at `address`, zero-extended.
static int read_value(Insn *insn, uint64_t address, unsigned width, uint64_t *value) {
    *value = 0;
    return read_guest(insn, address, value, width);
}

// The instruction at `rip`, of `length` bytes, from executable guest memory: 0 when it is the
// system instruction `op` still. The guest may have changed its code since it was translated.
static int decode_at(Insn *insn, uint64_t rip, size_t length, X86SystemOp op) {
    const GuestMemory *memory = x86_shadow_host(insn->state)->memory;
    if (length > sizeof(insn->raw)) return -1;
    lock_memory(insn->state);
    int readable = guest_memory_piece_prefix(memory, (GuestAddress){rip}, length, GUEST_EXEC) == length;
    if (readable) guest_memory_read(memory, rip, insn->raw, length);
    unlock_memory(insn->state);
    int compat = in_compat(insn->state);
    unsigned mode = x86_shadow_decode_mode(x86_shadow_host(insn->state), compat);
    int status = readable ? x86_decode_as(insn->raw, length, &insn->d, mode) : -1;
    if (status || insn->d.len != length) return -1;
    insn->rip = rip;
    insn->next = compat ? (uint32_t)(rip + length) : rip + length;
    if (op == X86_SYSTEM_COMPAT) {
        X86CompatKind kind = compat ? x86_compat_kind(&insn->d) : X86_COMPAT_INVALID;
        return kind == X86_COMPAT_EMULATED || kind == X86_COMPAT_ENTER ? 0 : -1;
    }
    if (op == X86_SYSTEM_XSAVE) return x86_insn_xsave_family(&insn->d) ? 0 : -1;
    if (op == X86_SYSTEM_PUSHF || op == X86_SYSTEM_POPF)
        return !insn->d.has_vex && insn->d.map == 0 && insn->d.opcode == (op == X86_SYSTEM_PUSHF ? 0x9cu : 0x9du) ? 0 : -1;
    return x86_insn_system(&insn->d) == op ? 0 : -1;
}

// The operand size of a far branch, IRET, POP or LFS in 64-bit mode: 32 bits by default, 64 with
// REX.W, 16 with 66.
static unsigned operand_width(const X86Decoded *d) { return d->ext & 8u ? 8 : d->has_66 ? 2 : 4; }

static uint64_t *gpr(X86ThreadState *state, unsigned index) { return &state->saved_rax + index; }

// A far CALL or JMP to selector:offset, a supported user code segment at any RPL its DPL 3 allows.
static void far_branch(Insn *insn, int call, unsigned width, uint64_t offset, uint64_t selector) {
    X86ThreadState *state = insn->state;
    if (!valid_code_selector(selector | 3u)) {
        invalid_code_selector(insn, selector);
        return;
    }
    if (call) {
        // Pushes CS, then the return address, each `width` bytes.
        uint64_t cs = state->segment_selectors[1], rsp = stack_address(state, x86_guest_rsp(state) - 2 * width);
        if (access_guest(insn, stack_address(state, rsp + width), &cs, width, ACCESS_WRITE) ||
            access_guest(insn, rsp, &insn->next, width, ACCESS_WRITE)) return;
        x86_set_guest_rsp(state, rsp);
    }
    set_code_segment(state, (uint16_t)(selector | 3u), offset);
}

static void far_call_or_jump(Insn *insn, int call) {
    unsigned width = operand_width(&insn->d);
    uint64_t address = x86_insn_operand_address(&insn->d, insn->raw, insn->state, insn->next);
    uint64_t offset, selector;
    if (read_value(insn, address, width, &offset) || read_value(insn, address + width, 2, &selector)) return;
    far_branch(insn, call, width, offset, selector);
}

// CALL ptr16:32 and JMP ptr16:32 (9A, EA) of 32-bit code: the offset, then the selector, in the
// immediate.
static void far_pointer(Insn *insn, int call) {
    unsigned width = operand_width(&insn->d);
    uint64_t offset = 0;
    uint16_t selector;
    memcpy(&offset, insn->raw + insn->d.imm_pos, width);
    memcpy(&selector, insn->raw + insn->d.imm_pos + width, 2);
    far_branch(insn, call, width, offset, selector);
}

static void far_return(Insn *insn) {
    X86ThreadState *state = insn->state;
    unsigned width = operand_width(&insn->d);
    uint64_t rsp = x86_guest_rsp(state), rip, cs;
    if (read_value(insn, rsp, width, &rip) || read_value(insn, rsp + width, width, &cs)) return;
    // A return goes to the same or an outer privilege level: RPL 3.
    if (!valid_code_selector(cs)) {
        invalid_code_selector(insn, cs);
        return;
    }
    uint16_t release = 0;
    if (insn->d.opcode == 0xca) memcpy(&release, insn->raw + insn->d.imm_pos, 2);
    x86_set_guest_rsp(state, stack_address(state, rsp + 2 * width + release));
    set_code_segment(state, (uint16_t)cs, rip);
}

static void interrupt_return(Insn *insn) {
    X86ThreadState *state = insn->state;
    unsigned width = operand_width(&insn->d);
    // 64-bit mode's IRET pops RIP, CS, RFLAGS, RSP and SS; 32-bit code's, which stays at its
    // privilege level, only EIP, CS and EFLAGS.
    int compat = in_compat(state);
    unsigned count = compat ? 3 : 5;
    uint64_t frame[5]; // RIP, CS, RFLAGS, RSP, SS
    for (unsigned i = 0; i < count; ++i)
        if (read_value(insn, stack_address(state, x86_guest_rsp(state) + i * width), width, &frame[i])) return;
    if (!valid_code_selector(frame[1])) {
        invalid_code_selector(insn, frame[1]);
        return;
    }
    if (!compat && (frame[4] & 0xffffu) != USER_DS) {
        general_protection(insn);
        return;
    }
    uint64_t rsp = compat ? stack_address(state, x86_guest_rsp(state) + 3 * width) : frame[3];
    state->saved_rflags = (state->saved_rflags & ~(uint64_t)USER_FLAGS) | (frame[2] & USER_FLAGS & ~(uint64_t)RFLAGS_AC);
    state->guest_tf = (frame[2] & RFLAGS_TF) != 0;
    state->guest_ac = (frame[2] & RFLAGS_AC) != 0;
    set_code_segment(state, (uint16_t)frame[1], frame[0]);
    x86_set_guest_rsp(state, rsp);
}

static void segment_branch(Insn *insn) {
    X86ThreadState *state = insn->state;
    unsigned width = in_compat(state) ? 4 : 8;
    uint64_t address = x86_insn_operand_address(&insn->d, insn->raw, state, insn->next);
    uint64_t target;
    if (read_value(insn, address, width, &target)) return;
    if (((insn->d.modrm >> 3) & 7u) == 2) {
        uint64_t rsp = stack_address(state, x86_guest_rsp(state) - width);
        if (access_guest(insn, rsp, &insn->next, width, ACCESS_WRITE)) return;
        x86_set_guest_rsp(state, rsp);
    }
    state->saved_rip = target;
}

// Sets the low `width` bytes of a general register as the CPU does: 4 clears the high half.
static void set_low(uint64_t *reg, uint64_t value, unsigned width) {
    if (width == 8) *reg = value;
    else if (width == 4) *reg = (uint32_t)value;
    else *reg = (*reg & ~((UINT64_C(1) << 8 * width) - 1)) | (value & ((UINT64_C(1) << 8 * width) - 1));
}

// RFLAGS' CF, PF, AF, ZF, SF and OF of CMP a, b at `width` bytes.
static uint64_t compare_flags(uint64_t a, uint64_t b, unsigned width) {
    uint64_t mask = width == 8 ? ~UINT64_C(0) : (UINT64_C(1) << 8 * width) - 1, sign = UINT64_C(1) << (8 * width - 1);
    a &= mask, b &= mask;
    uint64_t r = (a - b) & mask, flags = 0;
    if (a < b) flags |= 0x1;
    if (!(__builtin_popcount((unsigned)(r & 0xffu)) & 1)) flags |= 0x4;
    if ((a ^ b ^ r) & 0x10u) flags |= 0x10;
    if (!r) flags |= 0x40;
    if (r & sign) flags |= 0x80;
    if ((a ^ b) & (a ^ r) & sign) flags |= 0x800;
    return flags;
}

enum { STRING_BATCH = 4096 };

// MOV with moffs, the string instructions, XLAT, INS and OUTS with an FS or GS prefix in 64-bit
// code (X86_SYSTEM_SEGMENT_STRING), whose operand the translator has no ModRM to rewrite for. The
// segment's base is added to the offset (moffs, RSI, RBX + AL), which a 32-bit address size (67)
// first cuts to 32 bits, as x86_insn_operand_address does a ModRM operand's; STOS, SCAS and the
// destination of MOVS and CMPS are ES:RDI, which takes no override. With 67 the instruction's
// RSI, RDI and RCX are 32-bit registers, written zero-extended even when REP runs no iteration (as
// an Intel CPU does). REP runs STRING_BATCH iterations at most, then the instruction again, so that
// a signal is taken between batches as the CPU takes an interrupt between iterations; a fault
// leaves the registers as the iterations done left them, at the instruction. INS and OUTS raise
// #GP, as without I/O privilege; LOCK #UD. Each element is one access_guest: slow, for
// instructions compilers do not emit with these prefixes.
static void segment_string(Insn *insn) {
    X86ThreadState *state = insn->state;
    const X86Decoded *d = &insn->d;
    unsigned op = d->opcode;
    for (size_t i = 0; i < d->prefix_end; ++i)
        if (insn->raw[i] == 0xf0u) {
            invalid_opcode(insn);
            return;
        }
    if (op >= 0x6cu && op <= 0x6fu) {
        general_protection(insn);
        return;
    }
    uint64_t segment = d->has_gs ? state->gs_base : state->fs_base;
    uint64_t mask = d->has_67 ? UINT32_MAX : UINT64_MAX;
    unsigned width = !(op & 1u) || op == 0xd7u ? 1 : d->ext & 8u ? 8 : d->has_66 ? 2 : 4;
    uint64_t *rax = &state->saved_rax, *rcx = &state->saved_rcx, *rbx = &state->saved_rbx, *rsi = &state->saved_rsi,
             *rdi = &state->saved_rdi;
    uint64_t value = 0, other = 0;
    if (op <= 0xa3u || op == 0xd7u) {
        uint64_t offset = 0;
        if (op == 0xd7u) offset = (*rbx + (uint8_t)*rax) & mask;
        else memcpy(&offset, insn->raw + d->imm_pos, d->imm_size); // 4 bytes with 67, zero-extended
        if (op == 0xa2u || op == 0xa3u) {
            if (access_guest(insn, segment + offset, rax, width, ACCESS_WRITE)) return;
        } else {
            if (read_guest(insn, segment + offset, &value, width)) return;
            set_low(rax, value, width);
        }
        state->saved_rip = insn->next;
        return;
    }
    unsigned kind = op & ~1u; // A4 MOVS, A6 CMPS, AA STOS, AC LODS, AE SCAS
    int source = kind == 0xa4u || kind == 0xa6u || kind == 0xacu, destination = kind != 0xacu;
    int rep = d->pp == X86_PP_F3 || d->pp == X86_PP_F2;
    uint64_t step = state->saved_rflags & 0x400u ? (uint64_t)0 - width : width; // DF
    // A guest that single-steps (guest_tf) has its SIGTRAP after each iteration, at the instruction
    // until the last, as the CPU raises #DB.
    unsigned batch = state->guest_tf ? 1 : STRING_BATCH;
    for (unsigned done = 0; !rep || (*rcx & mask) != 0; ++done) {
        if (done == batch) {
            state->saved_rip = insn->rip;
            return;
        }
        uint64_t from = segment + (*rsi & mask), to = *rdi & mask;
        if (source && read_guest(insn, from, &value, width)) return;
        if (kind == 0xa4u && access_guest(insn, to, &value, width, ACCESS_WRITE)) return;
        if (kind == 0xaau && access_guest(insn, to, rax, width, ACCESS_WRITE)) return;
        if ((kind == 0xa6u || kind == 0xaeu) && read_guest(insn, to, &other, width)) return;
        if (kind == 0xacu) set_low(rax, value, width);
        if (kind == 0xa6u || kind == 0xaeu) {
            uint64_t flags = kind == 0xa6u ? compare_flags(value, other, width) : compare_flags(*rax, other, width);
            state->saved_rflags = (state->saved_rflags & ~(uint64_t)0x8d5u) | flags;
        }
        if (source) set_low(rsi, *rsi + step, d->has_67 ? 4 : 8);
        if (destination) set_low(rdi, *rdi + step, d->has_67 ? 4 : 8);
        if (!rep) break;
        set_low(rcx, *rcx - 1, d->has_67 ? 4 : 8);
        // REPE and REPNE of CMPS and SCAS: on while ZF is set (F3) or clear (F2).
        if ((kind == 0xa6u || kind == 0xaeu) && !(state->saved_rflags & 0x40u) == (d->pp == X86_PP_F3)) break;
    }
    if (d->has_67) {
        if (source) *rsi = (uint32_t)*rsi;
        if (destination) *rdi = (uint32_t)*rdi;
        if (rep) *rcx = (uint32_t)*rcx;
    }
    state->saved_rip = insn->next;
}

int x86_shadow_selector_base(const X86ThreadState *state, uint16_t selector, uint64_t *base) {
    // The table bit: the address space's LDT (modify_ldt); else the thread's GDT.
    if ((selector & 0xfffcu) && (selector & 4u)) return x86_shadow_ldt_base(state, (unsigned)selector >> 3, base);
    return x86_user_desc_base(state->compat_tls, selector, base);
}

static int load_segment(Insn *insn, uint64_t selector, unsigned index) {
    selector &= 0xffffu;
    if (index == 1 || index >= 6) {
        invalid_opcode(insn);
        return -1;
    }
    if (index == 2 && selector != USER_DS) {
        selector_fault(insn, (uint16_t)selector);
        return -1;
    }
    uint64_t base;
    if (x86_shadow_selector_base(insn->state, (uint16_t)selector, &base)) {
        selector_fault(insn, (uint16_t)selector);
        return -1;
    }
    if (index == 4) insn->state->fs_base = base;
    if (index == 5) insn->state->gs_base = base;
    insn->state->segment_selectors[index] = (uint16_t)selector;
    return 0;
}

static void segment(Insn *insn) {
    X86ThreadState *state = insn->state;
    const X86Decoded *d = &insn->d;
    uint64_t selector;
    if (d->map == 0) {
        unsigned index = (d->modrm >> 3) & 7u;
        if (index >= 6) {
            invalid_opcode(insn);
            return;
        }
        int direct = d->modrm >> 6 == 3;
        unsigned reg = (d->modrm & 7u) | ((d->ext & 1u) << 3);
        uint64_t address = direct ? 0 : x86_insn_operand_address(d, insn->raw, state, insn->next);
        if (d->opcode == 0x8c) {
            uint16_t value = state->segment_selectors[index];
            if (direct) {
                uint64_t *target = gpr(state, reg);
                *target = operand_width(d) == 2 ? (*target & ~UINT64_C(0xffff)) | value : value;
            } else if (access_guest(insn, address, &value, sizeof(value), ACCESS_WRITE)) return;
        } else {
            if (direct) selector = *gpr(state, reg);
            else if (read_value(insn, address, 2, &selector)) return;
            if (load_segment(insn, selector, index)) return;
        }
        state->saved_rip = insn->next;
        return;
    }
    if (d->opcode == 0xa1 || d->opcode == 0xa9) { // POP FS, POP GS: 64 (32-bit code: 32) bits, or 16 with 66
        unsigned width = d->has_66 ? 2 : in_compat(state) ? 4 : 8;
        if (read_value(insn, x86_guest_rsp(state), 2, &selector) || load_segment(insn, selector, d->opcode == 0xa9 ? 5 : 4)) return;
        x86_set_guest_rsp(state, stack_address(state, x86_guest_rsp(state) + width));
        state->saved_rip = insn->next;
        return;
    }
    // LFS, LGS r, m16:16/32/64: the offset into the register, the selector into the segment.
    unsigned width = operand_width(d);
    uint64_t address = x86_insn_operand_address(d, insn->raw, state, insn->next), offset;
    if (read_value(insn, address, width, &offset) || read_value(insn, address + width, 2, &selector) ||
        load_segment(insn, selector, d->opcode == 0xb5 ? 5 : 4))
        return;
    uint64_t *reg = gpr(state, ((d->modrm >> 3) & 7u) | ((d->ext & 4u) << 1));
    *reg = width == 2 ? (*reg & ~UINT64_C(0xffff)) | offset : offset; // a 32-bit one zero-extends
    state->saved_rip = insn->next;
}

static int guest_has(const X86ThreadState *state, GuestCpuFeature feature) {
    const GuestCpuModel *cpu = &x86_shadow_host(state)->policy.cpu;
    return cpu->machine == GUEST_X86_64 && guest_cpu_words_have(cpu->words, feature);
}

static int guest_has_pku(const X86ThreadState *state) { return guest_has(state, GUEST_X86_PKU); }

static void base_instruction(Insn *insn) {
    X86ThreadState *state = insn->state;
    if (in_compat(state) || !guest_has(state, GUEST_X86_FSGSBASE)) {
        invalid_opcode(insn);
        return;
    }
    const X86Decoded *d = &insn->d;
    const unsigned op = d->modrm >> 3 & 7u, reg = (d->modrm & 7u) | (d->ext & 1u) << 3;
    const uint64_t kept = d->ext & 8u ? UINT64_MAX : UINT32_MAX; // REX.W, or a 32-bit operand
    uint64_t *base = op & 1u ? &state->gs_base : &state->fs_base;
    if (op < 2) {
        if (reg == 4) x86_set_guest_rsp(state, *base & kept);
        else *gpr(state, reg) = *base & kept;
    } else {
        uint64_t value = (reg == 4 ? x86_guest_rsp(state) : *gpr(state, reg)) & kept;
        if ((uint64_t)((int64_t)(value << 16) >> 16) != value) { // not canonical
            general_protection_error(insn, 0);
            return;
        }
        *base = value; // the selector stays
    }
    state->saved_rip = insn->next;
}

static void protection_keys(Insn *insn, int write) {
    X86ThreadState *state = insn->state;
    if (!guest_has_pku(insn->state)) {
        invalid_opcode(insn);
        return;
    }
    // RDPKRU wants ECX 0, WRPKRU ECX and EDX 0.
    if ((uint32_t)state->saved_rcx || (write && (uint32_t)state->saved_rdx)) {
        general_protection(insn);
        return;
    }
    if (write) {
        state->pkru = (uint32_t)state->saved_rax;
    } else {
        state->saved_rax = state->pkru;
        state->saved_rdx = 0;
    }
    state->saved_rip = insn->next;
}

enum { XSAVE_LEGACY_AND_HEADER = 512 + 64 };

// Where component c (2 to 62) of an XSAVE area is, on this host's layout (CPUID 0xd): in the
// standard form, or with bit 63 of the header's XCOMP_BV in the compacted form of the components
// XCOMP_BV names (*size 0 when it does not).
// The host's (guest_host_cpu) components are those of its XCR0, of which XCOMP_BV names some only.
static void xstate_place(unsigned c, uint64_t xcomp_bv, uint64_t *offset, uint64_t *size) {
    const GuestHostCpu *cpu = guest_host_cpu();
    const GuestX86Xstate *area = &cpu->xstate;
    *offset = *size = 0;
    if (c >= GUEST_X86_XSTATE_COMPONENTS) return;
    if (!(xcomp_bv >> 63)) {
        *offset = area->offset[c];
        *size = area->bytes[c];
        return;
    }
    uint64_t at = XSAVE_LEGACY_AND_HEADER;
    for (unsigned i = 2; i <= c; ++i) {
        if (!(xcomp_bv >> i & 1)) continue;
        if (cpu->xstate_aligned >> i & 1) at = (at + 63) & ~(uint64_t)63; // aligned in the compacted form
        if (i == c) *size = area->bytes[i];
        else at += area->bytes[i];
    }
    *offset = at;
}

// The bytes from the start of an XSAVE area that XRSTOR reads to load `components` from it.
static uint64_t xrstor_extent(uint64_t components, uint64_t xcomp_bv) {
    uint64_t end = XSAVE_LEGACY_AND_HEADER;
    for (unsigned c = 2; c < 63; ++c) {
        if (!(components >> c & 1)) continue;
        uint64_t offset, size;
        xstate_place(c, xcomp_bv, &offset, &size);
        if (size && offset + size > end) end = offset + size;
    }
    return end;
}

static uint32_t mxcsr_mask(void) {
    _Alignas(16) unsigned char area[512];
    memset(area, 0, sizeof(area));
    __asm__ volatile("fxsave64 %0" : "=m"(area));
    uint32_t mask;
    memcpy(&mask, area + 28, sizeof(mask));
    return mask ? mask : 0xffbf; // 0: the default mask
}

// In 32-bit code, xmm8 to xmm15, the upper halves of ymm8-15 and zmm8-15, and zmm16-31 are the
// 64-bit code's (Wine's): an image the CPU loaded into the thread state (load_extended) keeps
// theirs from `before`, the state as it was. A component the load left in its initial state
// (XSTATE_BV clear) whose wide registers are not zero is written out whole, zeros and theirs: it is
// then in use (XINUSE) where the CPU, which tracks it apart from the registers' values, has it in
// its initial state until 32-bit code writes the component again (an XSAVE in between writes it).
static void keep_wide_registers(unsigned char *saved, const unsigned char *before, uint64_t load) {
    static const struct { unsigned c, from, to; } wide[] = {{1, 288, 416}, {2, 128, 256}, {6, 256, 512}, {7, 0, 1024}};
    uint64_t old_bv, new_bv;
    memcpy(&old_bv, before + 512, 8);
    memcpy(&new_bv, saved + 512, 8);
    for (size_t k = 0; k < sizeof(wide) / sizeof(wide[0]); ++k) {
        unsigned c = wide[k].c;
        if (!(load >> c & 1) || !((old_bv | new_bv) >> c & 1)) continue;
        uint64_t offset = 0, size = 416;
        if (c > 1) xstate_place(c, 0, &offset, &size);
        if (!size) continue;
        size_t from = wide[k].from, length = wide[k].to - wide[k].from;
        int wide_values = 0;
        for (size_t i = 0; (old_bv >> c & 1) && i < length; ++i) wide_values |= before[offset + from + i];
        if (!(new_bv >> c & 1)) { // the component in its initial state: so it stays, if theirs are zeros
            if (!wide_values) continue;
            if (c == 1) memset(saved + 160, 0, 256);
            else memset(saved + offset, 0, size);
            new_bv |= UINT64_C(1) << c;
        }
        if (old_bv >> c & 1) memcpy(saved + offset + from, before + offset + from, length);
        else memset(saved + offset + from, 0, length);
    }
    memcpy(saved + 512, &new_bv, 8);
}

static int guest_amd(const X86ThreadState *state) {
    return guest_cpu_vendor(&x86_shadow_host(state)->policy.cpu) == GUEST_CPU_VENDOR_AMD;
}

// The selectors of the x87 pointers of a guest of AMD's, which FNSTENV, FNSAVE and 32-bit code's
// FXSAVE store (APM vol. 1, 6.3.5): FCS the code segment of the last non-control x87 instruction,
// FDS the data segment of the last with a memory operand. 64-bit mode's images have neither, and
// the CPU's are the translation's: FCS is the guest's CS; FDS the selector of the segment register
// translated code noted for that operand (X86_X87_NOTE_FDS: an override, SS for an EBP or ESP
// base), else, after FLDENV, FRSTOR or XRSTOR, the guest's DS; each 0 where its pointer is
// (FNINIT's) (refactor/37-ir.md, 11.6). Intel's guests have theirs as the CPU stores them.
static void amd_x87_selectors(const X86ThreadState *state, uint16_t *fcs, uint16_t *fds) {
    const unsigned char *image = x86_xsave_area((X86ThreadState *)state);
    uint64_t fip, fdp;
    memcpy(&fip, image + 8, 8), memcpy(&fdp, image + 16, 8);
    *fcs = fip ? state->segment_selectors[1] : 0;
    unsigned segment = state->x87_note[X86_X87_NOTE_FDS];
    *fds = fdp ? state->segment_selectors[segment && segment <= 6 ? segment - 1 : 3] : 0;
}

// An AMD host's XSAVE does not store FOP, FIP and FDP while FSW.ES is clear, which its XRSTOR
// loaded: of a guest of AMD's, the thread state's image `saved` takes them from `from` (FXSAVE64's
// layout with `wide`, else the 32-bit one's) after the engine ran XSAVE into it.
static void keep_x87_pointers(const X86ThreadState *state, unsigned char *saved, const unsigned char *from, int wide) {
    uint64_t bv;
    uint16_t fsw;
    memcpy(&bv, saved + 512, 8);
    memcpy(&fsw, saved + 2, 2);
    if (!guest_amd(state) || !(bv & 1) || fsw & 0x80) return;
    uint64_t fip = 0, fdp = 0;
    memcpy(saved + 6, from + 6, 2);
    memcpy(&fip, from + 8, wide ? 8 : 4);
    memcpy(&fdp, from + 16, wide ? 8 : 4);
    memcpy(saved + 8, &fip, 8);
    memcpy(saved + 16, &fdp, 8);
}

// ---- XSAVE's family on a host that runs none (Rosetta 2) -----------------------------------------
//
// X86ShadowSpace.emulate_xsave: the thread state's area is XSAVE's standard format, which the engine
// fills with FXSAVE and the upper halves of ymm0-15 (shadow_entry.S, X86_SAVE_FXSAVE), x87, SSE and
// AVX alone. The guest's XSAVE, XSAVEOPT and XSAVEC store from it and its XRSTOR loads into it, in
// memory, as the CPU would: what is stored and where (the standard format, or the compacted one,
// which for these three components is the same offsets), and the header. XSAVEOPT stores as XSAVE,
// which the guest cannot tell apart (it only skips what it may). A component the thread's XSTATE_BV
// has clear is in its initial state: XSAVE clears its bit, XSAVEC does not store it. XSAVES and
// XRSTORS (supervisor state, which no guest's CPU has here) raise #UD.

enum { EMULATED_X87 = 1, EMULATED_SSE = 2, EMULATED_AVX = 4, EMULATED_AVX_OFFSET = 576, EMULATED_AVX_BYTES = 256 };

static int emulating_xsave(const X86ThreadState *state) { return state->use_xsaveopt == X86_SAVE_FXSAVE; }

// Stores the components `rfbm` of the thread state into `image`, the guest's area as it was.
static void emulated_store(const X86ThreadState *state, int compacted, uint64_t rfbm, unsigned char *image) {
    const unsigned char *saved = x86_xsave_area((X86ThreadState *)state);
    uint64_t saved_bv;
    memcpy(&saved_bv, saved + 512, 8);
    rfbm &= state->xsave_mask;
    uint64_t in_use = saved_bv & rfbm;
    uint64_t written = compacted ? in_use : rfbm; // XSAVEC stores only what is not in its initial state
    if (written & EMULATED_X87) memcpy(image, saved, 24), memcpy(image + 32, saved + 32, 128);
    if (rfbm & (EMULATED_SSE | EMULATED_AVX)) memcpy(image + 24, saved + 24, 8); // MXCSR, MXCSR_MASK
    if (written & EMULATED_SSE) memcpy(image + 160, saved + 160, 256);
    if (written & EMULATED_AVX) memcpy(image + EMULATED_AVX_OFFSET, saved + EMULATED_AVX_OFFSET, EMULATED_AVX_BYTES);
    if (compacted) {
        uint64_t header[8] = {in_use, rfbm | UINT64_C(1) << 63};
        memcpy(image + 512, header, sizeof(header));
    } else {
        uint64_t bv;
        memcpy(&bv, image + 512, 8);
        bv = (bv & ~rfbm) | in_use;
        memcpy(image + 512, &bv, 8);
    }
}

// Loads the components `load` of the XSAVE image `area` (checked as XRSTOR checks it) into the
// thread state: the image's, or a component's initial state where its XSTATE_BV has it clear.
static void emulated_load(X86ThreadState *state, const unsigned char *area, uint64_t load) {
    unsigned char *saved = x86_xsave_area(state);
    uint64_t header[2];
    memcpy(header, area + 512, sizeof(header));
    load &= state->xsave_mask;
    uint64_t from = header[0] & load;
    if (load & EMULATED_X87) {
        if (from & EMULATED_X87) {
            memcpy(saved, area, 24), memcpy(saved + 32, area + 32, 128);
        } else { // FNINIT's: FCW 0x37f, the rest zero, every register empty
            memset(saved, 0, 24), memset(saved + 32, 0, 128);
            saved[0] = 0x7f, saved[1] = 0x03;
        }
    }
    // MXCSR: from an area with SSE or AVX state; of a compacted one, only with SSE state.
    if (header[1] >> 63 ? from & EMULATED_SSE : load & (EMULATED_SSE | EMULATED_AVX)) memcpy(saved + 24, area + 24, 4);
    if (load & EMULATED_SSE) {
        if (from & EMULATED_SSE) memcpy(saved + 160, area + 160, 256);
        else memset(saved + 160, 0, 256);
    }
    if (load & EMULATED_AVX) {
        if (from & EMULATED_AVX) memcpy(saved + EMULATED_AVX_OFFSET, area + EMULATED_AVX_OFFSET, EMULATED_AVX_BYTES);
        else memset(saved + EMULATED_AVX_OFFSET, 0, EMULATED_AVX_BYTES);
    }
    // Each component loaded now holds its values, its initial state's included.
    uint64_t bv;
    memcpy(&bv, saved + 512, 8);
    bv |= load;
    memcpy(saved + 512, &bv, 8);
}

// XSAVE, XSAVEOPT, XSAVEC in 64-bit code (X86_SYSTEM_XSAVE); 32-bit code's are vector_image's.
static void store_extended_state(Insn *insn) {
    X86ThreadState *state = insn->state;
    const X86Decoded *d = &insn->d;
    unsigned group = (d->modrm >> 3) & 7u;
    int compacted = d->opcode == 0xc7;
    if (!emulating_xsave(state) || (compacted && group != 4)) { // XSAVES, XRSTORS
        invalid_opcode(insn);
        return;
    }
    uint64_t address = x86_insn_operand_address(d, insn->raw, state, insn->next);
    if (address & 63) {
        general_protection(insn);
        return;
    }
    uint64_t xcr0 = 0;
    if (guest_cpu_x86_xgetbv(&x86_shadow_host(state)->policy.cpu, 0,
                             guest_host_cpu()->model.words[GUEST_CPU_X86_XCR0], &xcr0)) {
        invalid_opcode(insn); // no OSXSAVE: XSAVE raises #UD
        return;
    }
    uint64_t rfbm = ((uint64_t)(uint32_t)state->saved_rdx << 32 | (uint32_t)state->saved_rax) & xcr0;
    size_t size = EMULATED_AVX_OFFSET + (rfbm & EMULATED_AVX ? EMULATED_AVX_BYTES : 0);
    _Alignas(64) unsigned char image[EMULATED_AVX_OFFSET + EMULATED_AVX_BYTES];
    if (access_guest(insn, address, image, size, ACCESS_UPDATE)) return;
    x86_shadow_guest_fip(state);
    emulated_store(state, compacted, rfbm, image);
    if (access_guest(insn, address, image, size, ACCESS_WRITE)) return;
    state->saved_rip = insn->next;
}

// Loads the components `load` of the XSAVE image at `area` (REX.W's format with rex_w, else the
// 32-bit one) into the thread state's (x86_xsave_area). The CPU reads the image: XRSTOR loads only
// `load`, and XSAVE stores only those into the thread state's, so the live registers in between,
// the engine's, are the engine's to clobber (the dispatcher loads the state's).
static void load_extended(X86ThreadState *state, const void *area, uint64_t load, int rex_w) {
    unsigned char *saved = x86_xsave_area(state);
    unsigned char before[X86_XSAVE_BYTES];
    int compat = in_compat(state);
    if (compat) memcpy(before, saved, X86_XSAVE_BYTES);
    uint32_t load_low = (uint32_t)load, load_high = (uint32_t)(load >> 32);
#define VECTOR_CLOBBERS                                                                                         \
    "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", \
        "xmm12", "xmm13", "xmm14", "xmm15", "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)"
    if (emulating_xsave(state))
        emulated_load(state, area, load);
    else if (rex_w)
        __asm__ volatile("xrstor64 (%0)\n\txsave64 (%1)" : : "r"(area), "r"(saved), "a"(load_low), "d"(load_high) : VECTOR_CLOBBERS);
    else
        __asm__ volatile("xrstor (%0)\n\txsave64 (%1)" : : "r"(area), "r"(saved), "a"(load_low), "d"(load_high) : VECTOR_CLOBBERS);
#undef VECTOR_CLOBBERS
    if (compat) keep_wide_registers(saved, before, load);
    uint64_t area_bv;
    memcpy(&area_bv, (const unsigned char *)area + 512, 8);
    if (load & area_bv & 1) keep_x87_pointers(state, saved, area, rex_w);
    if (load & 1) state->x87_note[X86_X87_NOTE_FDS] = 0; // FDS: the guest's DS (amd_x87_selectors)
}

static void restore_extended_state(Insn *insn) {
    X86ThreadState *state = insn->state;
    const X86Decoded *d = &insn->d;
    if (d->pp != X86_PP_NONE) { // XRSTOR takes no mandatory prefix
        invalid_opcode(insn);
        return;
    }
    uint64_t address = x86_insn_operand_address(d, insn->raw, state, insn->next);
    if (address & 63) {
        general_protection(insn);
        return;
    }
    uint64_t xcr0 = guest_host_cpu()->model.words[GUEST_CPU_X86_XCR0]; // the host's record: no XGETBV
    if (!emulating_xsave(state)) {
        uint32_t low, high;
        __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
        xcr0 = (uint64_t)high << 32 | low;
    }
    uint64_t requested = (uint64_t)(uint32_t)state->saved_rdx << 32 | (uint32_t)state->saved_rax;
    uint64_t header[8];
    uint32_t mxcsr;
    if (read_guest(insn, address + 512, header, sizeof(header)) || read_guest(insn, address + 24, &mxcsr, 4)) return;
    uint64_t xstate_bv = header[0], xcomp_bv = header[1];
    // The header checks of XRSTOR (Intel SDM 13.8): #GP when they fail.
    int bad;
    if (xcomp_bv >> 63) {
        uint64_t components = xcomp_bv & ~(UINT64_C(1) << 63);
        bad = (components & ~xcr0) || (xstate_bv & ~components) || header[2] || header[3] || header[4] ||
              header[5] || header[6] || header[7];
    } else {
        bad = (xstate_bv & ~xcr0) || xcomp_bv || header[2];
    }
    uint64_t rfbm = requested & xcr0;
    // MXCSR comes from the area with SSE or AVX state; in the compacted form only when the area has
    // SSE state (as the CPU does it: an area of AVX state alone has none).
    uint64_t mxcsr_from = xcomp_bv >> 63 ? rfbm & xstate_bv & 2 : rfbm & 6;
    if (!bad && mxcsr_from && (mxcsr & ~mxcsr_mask())) bad = 1;
    if (bad) {
        general_protection(insn);
        return;
    }
    // PKRU is the guest's own (protection_keys): its initial value, 0, or the area's.
    uint32_t pkru = state->pkru;
    if (rfbm & XSTATE_PKRU && guest_has_pku(insn->state)) {
        pkru = 0;
        uint64_t offset, size;
        xstate_place(9, xcomp_bv, &offset, &size);
        if (xstate_bv & XSTATE_PKRU && size && read_guest(insn, address + offset, &pkru, sizeof(pkru))) return;
    }
    // Of the rest, only what the thread state keeps. The components go straight from the guest's
    // area into the thread state's, under the memory lock so the area stays; the live registers in
    // between are the engine's to clobber (the dispatcher loads the state's).
    uint64_t load = rfbm & state->xsave_mask & ~(uint64_t)XSTATE_PKRU;
    size_t extent = (size_t)xrstor_extent(load & xstate_bv, xcomp_bv);
    const GuestMemory *memory = x86_shadow_host(insn->state)->memory;
    lock_memory(insn->state);
    size_t readable = guest_memory_piece_prefix(memory, (GuestAddress){address}, extent, GUEST_READ);
    if (readable == extent) load_extended(state, guest_memory_data(memory, address), load, (d->ext & 8u) != 0);
    unlock_memory(insn->state);
    if (readable < extent) {
        unsigned char byte;
        read_guest(insn, address + readable, &byte, 1); // raises the fault there
        return;
    }
    state->pkru = pkru;
    state->saved_rip = insn->next;
}

int64_t x86_shadow_tls_area(X86ThreadState *state, int set, X86TlsDescriptor *desc) {
    X86ThreadSegments thread = {state->compat_tls, state->segment_selectors[4], state->segment_selectors[5],
                                &state->fs_base, &state->gs_base};
    return x86_user_desc_tls_area(&thread, set, desc);
}

// Linux's i386 set_thread_area, for a host that leaves int $0x80 to the engine
// (X86ShadowHost.ia32_syscalls 0). Descriptors stay in the guest thread state.
static int64_t set_thread_area(X86ThreadState *state, uint32_t address) {
    const GuestMemory *memory = x86_shadow_host(state)->memory;
    X86TlsDescriptor desc;
    int64_t result = -LINUX_EFAULT;
    lock_memory(state);
    if (guest_copy_in(memory, address, &desc, sizeof(desc))) goto out;
    int allocate = desc.entry == -1;
    result = x86_shadow_tls_area(state, 1, &desc);
    if (!result && allocate && guest_copy_out(memory, address, &desc.entry, sizeof(desc.entry))) result = -LINUX_EFAULT;
out:
    unlock_memory(state);
    return result;
}

void x86_shadow_set_base(X86ThreadState *state, unsigned index, uint64_t base) {
    state->segment_selectors[index] = 0;
    if (index == 4) state->fs_base = base;
    else state->gs_base = base;
}

void x86_shadow_thread_tls(X86ThreadState *state, uint64_t tls) {
    if (state->fs_base != tls) x86_shadow_set_base(state, 4, tls);
}

// arch_prctl(2) for the bases of FS and GS, as Linux's do_arch_prctl_64: a base at or above
// TASK_SIZE_MAX is EPERM, a GET stores 8 bytes or fails with EFAULT, and every other code is
// EINVAL. Both bases are the guest's own, in the thread state: translated code adds them to fs: and
// gs: operands (shadow_emit.c, emit_plain), while the host's GS base stays the engine's thread
// block. Called from a system call, whose class (MMR) holds the address space's lock already.
int64_t x86_shadow_arch_prctl(X86ThreadState *state, uint64_t code, uint64_t argument) {
    enum { SET_GS = 0x1001, SET_FS = 0x1002, GET_FS = 0x1003, GET_GS = 0x1004 };
    const uint64_t task_size_max = guest_abi_x86_64.task_size;
    switch (code) {
    case SET_FS:
    case SET_GS:
        if (argument >= task_size_max) return -LINUX_EPERM;
        x86_shadow_set_base(state, code == SET_FS ? 4 : 5, argument);
        return 0;
    case GET_FS:
    case GET_GS: {
        uint64_t base = code == GET_FS ? state->fs_base : state->gs_base;
        return guest_copy_out(x86_shadow_host(state)->memory, argument, &base, sizeof(base)) ? -LINUX_EFAULT : 0;
    }
    default:
        return -LINUX_EINVAL;
    }
}

void x86_shadow_thread_bases(X86ThreadState *state, int set, uint64_t base[2]) {
    if (set) {
        state->fs_base = base[0];
        state->gs_base = base[1];
    } else {
        base[0] = state->fs_base;
        base[1] = state->gs_base;
    }
}

int64_t x86_shadow_compat_syscall(X86ThreadState *state) {
    if ((uint32_t)state->saved_rax == 243)
        return set_thread_area(state, (uint32_t)state->saved_rbx);
    return -LINUX_ENOSYS;
}

static void interrupt(Insn *insn) {
    uint8_t vector = insn->raw[insn->d.imm_pos];
    switch (vector) {
    case 3: raise_at(insn, LINUX_SIGTRAP, LINUX_SI_KERNEL, 0, 1); return;
    case 4: raise_trap(insn, TRAP_OF, 1); return;
    case 0x80: // as SYSCALL, no single-step trap after it (x86_64_shadow_handle_syscall)
        insn->state->step_pending = 0;
        insn->state->saved_rip = insn->next;
        if (insn->state->engine->host.ia32_syscalls) insn->state->ia32_call = 1; // the host's (handle_trap)
        else insn->state->saved_rax = x86_shadow_compat_syscall(insn->state);
        return;
    default: // a gate user mode may not use: #GP whose error code names the IDT entry
        general_protection_error(insn, (uint32_t)vector << 3 | 2u);
        return;
    }
}

// ---- What 32-bit code has and 64-bit mode lacks (X86_SYSTEM_COMPAT, arch/x86_64/compat.h) --------

enum { FLAG_CF = 0x1, FLAG_PF = 0x4, FLAG_AF = 0x10, FLAG_ZF = 0x40, FLAG_SF = 0x80, FLAG_OF = 0x800 };

static void set_flag(X86ThreadState *state, uint64_t flag, int on) {
    state->saved_rflags = on ? state->saved_rflags | flag : state->saved_rflags & ~flag;
}

static void set_al(X86ThreadState *s, uint8_t v) { s->saved_rax = (s->saved_rax & ~UINT64_C(0xff)) | v; }

// DAA, DAS, AAA, AAS, AAM and AAD, as the guest's vendor's CPU does them (arch/x86_64/bcd.h).
static void decimal_adjust(Insn *insn, uint8_t op, uint8_t imm) {
    X86ThreadState *state = insn->state;
    uint16_t ax = (uint16_t)state->saved_rax;
    uint32_t flags = (uint32_t)state->saved_rflags;
    if (x86_bcd(op, imm, guest_amd(state), &ax, &flags)) {
        raise_at(insn, 8, 1, insn->rip, 0); // AAM 0: #DE, SIGFPE, FPE_INTDIV
        return;
    }
    state->saved_rax = (state->saved_rax & ~UINT64_C(0xffff)) | ax;
    state->saved_rflags = (state->saved_rflags & ~(uint64_t)X86_BCD_FLAGS) | (flags & X86_BCD_FLAGS);
    state->saved_rip = insn->next;
}

// PUSH of a segment register with a 32-bit operand: ESP moves by 4, and the selector goes into the
// slot as the guest's vendor's CPU puts it there (the SDM allows either): Intel's with a 16-bit
// store, which leaves the slot's upper half as it was, AMD's zero-extended to 32 bits. Measured:
// compat_fuzz's stack hash on an AMD EPYC 7763, of the cases that push one (refactor/37-ir.md, 11.6).
static void push_selector32(Insn *insn, uint16_t selector) {
    X86ThreadState *state = insn->state;
    uint64_t rsp = stack_address(state, x86_guest_rsp(state) - 4);
    uint32_t slot = 0;
    if (!guest_amd(state) && access_guest(insn, rsp, &slot, 4, ACCESS_UPDATE)) return;
    slot = (slot & 0xffff0000u) | selector;
    if (access_guest(insn, rsp, &slot, 4, ACCESS_WRITE)) return;
    x86_set_guest_rsp(state, rsp);
    state->saved_rip = insn->next;
}

// ---- FXSAVE, FXRSTOR and XSAVE's family in 32-bit code (X86_COMPAT_EMULATED) ---------------------
//
// In 32-bit code these see xmm0 to xmm7 (and ymm0-7, zmm0-7) alone: FXSAVE and XSAVE leave the
// image's bytes for the others as they were, FXRSTOR (as XRSTOR, restore_extended_state) leaves
// the registers, which are the 64-bit code's. 64-bit mode's instructions see all of them, so the
// engine runs them: the CPU stores the guest's registers, loaded from the thread state, into a copy
// of the guest's image, which makes XINUSE, the init optimization, the compacted format and the rest
// the CPU's own, and the engine puts back the bytes 32-bit code does not write before the copy goes
// to the guest. The x87 instruction pointer in an image is where the translated code was (FIP), not
// the guest's instruction.

enum { IMAGE_FXSAVE, IMAGE_XSAVE, IMAGE_XSAVEOPT, IMAGE_XSAVEC };

// The CPU stores the thread state's registers into `out` with FXSAVE, or XSAVE, XSAVEOPT, XSAVEC of
// components `rfbm`.
static void store_extended(X86ThreadState *state, int kind, uint64_t rfbm, unsigned char *out) {
    const unsigned char *saved = x86_xsave_area(state);
    uint32_t mxcsr, mask_low = (uint32_t)state->xsave_mask, mask_high = (uint32_t)(state->xsave_mask >> 32);
#define STORE_AS(insn)                                                                                          \
    __asm__ volatile("stmxcsr %[m]\n\tmov %[ml], %%eax\n\tmov %[mh], %%edx\n\txrstor64 (%[img])\n\t"         \
                     "mov %[rl], %%eax\n\tmov %[rh], %%edx\n\t" insn " (%[out])\n\tfninit\n\tldmxcsr %[m]"     \
                     : [m] "+m"(mxcsr)                                                                          \
                     : [img] "r"(saved), [out] "r"(out), [ml] "r"(mask_low), [mh] "r"(mask_high),              \
                       [rl] "r"((uint32_t)rfbm), [rh] "r"((uint32_t)(rfbm >> 32))                               \
                     : "eax", "edx", "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", \
                       "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "st", "st(1)",     \
                       "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)")
    switch (kind) {
    case IMAGE_FXSAVE: STORE_AS("fxsave"); break;
    case IMAGE_XSAVE: STORE_AS("xsave"); break;
    case IMAGE_XSAVEOPT: STORE_AS("xsaveopt"); break;
    default: STORE_AS("xsavec"); break;
    }
#undef STORE_AS
}

// FXSAVE (0F AE /0), FXRSTOR (/1), XSAVE (/4), XSAVEOPT (/6), XSAVEC (0F C7 /4) in 32-bit code.
static void vector_image(Insn *insn, unsigned group, int xsavec) {
    enum { SSE = 1u << 1, AVX = 1u << 2, ZMM_HI256 = 1u << 6, HI16_ZMM = 1u << 7 };
    X86ThreadState *state = insn->state;
    uint64_t address = x86_insn_operand_address(&insn->d, insn->raw, state, insn->next);
    int fx = group <= 1;
    if (address & (fx ? 15u : 63u)) { // aligned, else #GP
        general_protection(insn);
        return;
    }
    _Alignas(64) unsigned char image[X86_XSAVE_BYTES];
    if (group == 1) { // FXRSTOR: XRSTOR of x87 and SSE from the 512 bytes, with MXCSR's #GP
        if (read_guest(insn, address, image, 512)) return;
        uint32_t mxcsr;
        memcpy(&mxcsr, image + 24, 4);
        if (mxcsr & ~mxcsr_mask()) {
            general_protection(insn);
            return;
        }
        uint64_t header[8] = {3};
        memcpy(image + 512, header, sizeof(header));
        load_extended(state, image, 3, 0);
        state->saved_rip = insn->next;
        return;
    }
    uint64_t rfbm = (state->saved_rdx << 32 | (uint32_t)state->saved_rax) & state->xsave_mask;
    size_t size = fx ? 512 : (size_t)xrstor_extent(rfbm, xsavec ? rfbm | UINT64_C(1) << 63 : 0);
    unsigned char original[X86_XSAVE_BYTES];
    if (access_guest(insn, address, image, size, ACCESS_UPDATE)) return;
    memcpy(original, image, size);
    x86_shadow_guest_fip(state);
    if (emulating_xsave(state) && fx) // FXSAVE's legacy area: x87, MXCSR and the XMM registers
        memcpy(image, x86_xsave_area(state), 416);
    else if (emulating_xsave(state))
        emulated_store(state, xsavec, rfbm, image);
    else
        store_extended(state, fx ? IMAGE_FXSAVE : xsavec ? IMAGE_XSAVEC : group == 6 ? IMAGE_XSAVEOPT : IMAGE_XSAVE,
                       rfbm, image);
    // What 32-bit code's leaves as it was: xmm8-15, the upper halves of ymm8-15 and zmm8-15, zmm16-31.
    uint64_t xcomp_bv = 0, offset, bytes;
    if (!fx) memcpy(&xcomp_bv, image + 520, 8);
    // The x87 pointers as the guest's vendor's CPU saves them: an AMD one only while ES is set
    // (refactor/37-ir.md, 11.6). An AMD host's does so itself; an Intel host's, for a guest that
    // started on AMD's, is told here.
    uint16_t fsw;
    uint64_t xstate_bv = 1;
    memcpy(&fsw, image + 2, 2);
    if (!fx) memcpy(&xstate_bv, image + 512, 8); // the x87 state written (not left for its initial state)
    if ((fx || (rfbm & xstate_bv & 1)) && guest_amd(state)) {
        if (!(fsw & 0x80)) memset(image + 6, 0, 18); // FOP, FIP and FCS, FDP and FDS
        else {                                       // the 32-bit layout's FCS and FDS
            uint16_t fcs, fds;
            amd_x87_selectors(state, &fcs, &fds);
            memcpy(image + 12, &fcs, 2), memcpy(image + 20, &fds, 2);
        }
    }
    if (fx || rfbm & SSE) memcpy(image + 288, original + 288, 128);
    if (!fx && rfbm & AVX && (xstate_place(2, xcomp_bv, &offset, &bytes), bytes))
        memcpy(image + offset + 128, original + offset + 128, 128);
    if (!fx && rfbm & ZMM_HI256 && (xstate_place(6, xcomp_bv, &offset, &bytes), bytes))
        memcpy(image + offset + 256, original + offset + 256, 256);
    if (!fx && rfbm & HI16_ZMM && (xstate_place(7, xcomp_bv, &offset, &bytes), bytes))
        memcpy(image + offset, original + offset, 1024);
    if (access_guest(insn, address, image, size, ACCESS_WRITE)) return;
    state->saved_rip = insn->next;
}
static void compat_instruction(Insn *insn) {
    X86ThreadState *state = insn->state;
    const X86Decoded *d = &insn->d;
    if (!in_compat(state)) {
        invalid_opcode(insn);
        return;
    }
    uint8_t op = d->opcode;
    if (d->map == 1) {
        if (op == 0xa0 || op == 0xa8) { // PUSH FS, PUSH GS
            push_selector32(insn, state->segment_selectors[op == 0xa0 ? 4 : 5]);
            return;
        }
        unsigned group = (d->modrm >> 3) & 7u;
        if (op == 0xae || op == 0xc7) { // FXSAVE FXRSTOR XSAVE XRSTOR XSAVEOPT, XSAVEC (compat.c)
            vector_image(insn, group, op == 0xc7);
            return;
        }
        if (op == 0xb2) { // LSS r32, m16:32
            unsigned width = operand_width(d);
            uint64_t address = x86_insn_operand_address(d, insn->raw, state, insn->next), offset, selector;
            if (read_value(insn, address, width, &offset) || read_value(insn, address + width, 2, &selector) ||
                load_segment(insn, selector, 2))
                return;
            uint64_t *reg = gpr(state, (d->modrm >> 3) & 7u);
            *reg = width == 2 ? (*reg & ~UINT64_C(0xffff)) | offset : offset;
            state->saved_rip = insn->next;
            return;
        }
        invalid_opcode(insn);
        return;
    }
    switch (op) {
    case 0x06: case 0x0e: case 0x16: case 0x1e: // PUSH ES, CS, SS, DS
        push_selector32(insn, state->segment_selectors[op >> 3]);
        return;
    case 0x07: case 0x17: case 0x1f: { // POP ES, SS, DS
        uint64_t selector;
        if (read_value(insn, x86_guest_rsp(state), 2, &selector) || load_segment(insn, selector, op >> 3)) return;
        x86_set_guest_rsp(state, stack_address(state, x86_guest_rsp(state) + 4));
        state->saved_rip = insn->next;
        return;
    }
    case 0x27: case 0x2f: case 0x37: case 0x3f: case 0xd4: case 0xd5:
        decimal_adjust(insn, op, d->imm_size ? insn->raw[d->imm_pos] : 0);
        return;
    case 0xd6: // SALC
        set_al(state, state->saved_rflags & FLAG_CF ? 0xff : 0);
        state->saved_rip = insn->next;
        return;
    case 0xce: // INTO: #OF, which Linux reports as INT 4 does
        if (state->saved_rflags & FLAG_OF) raise_trap(insn, TRAP_OF, 1);
        else state->saved_rip = insn->next;
        return;
    case 0x62: { // BOUND r32, m32&32: #BR, SIGSEGV as Linux sends it, at the instruction
        uint64_t address = x86_insn_operand_address(d, insn->raw, state, insn->next), low, high;
        unsigned width = operand_width(d);
        if (read_value(insn, address, width, &low) || read_value(insn, address + width, width, &high)) return;
        uint64_t value = *gpr(state, (d->modrm >> 3) & 7u);
        int64_t v = width == 2 ? (int16_t)value : (int32_t)value;
        int64_t lo = width == 2 ? (int16_t)low : (int32_t)low, hi = width == 2 ? (int16_t)high : (int32_t)high;
        if (v < lo || v > hi) raise_trap(insn, TRAP_BR, 0);
        else state->saved_rip = insn->next;
        return;
    }
    case 0x63: { // ARPL r/m16, r16
        uint16_t src = (uint16_t)*gpr(state, (d->modrm >> 3) & 7u), dst;
        int direct = d->modrm >> 6 == 3;
        uint64_t address = direct ? 0 : x86_insn_operand_address(d, insn->raw, state, insn->next), value = 0;
        if (direct) dst = (uint16_t)*gpr(state, d->modrm & 7u);
        else if (read_value(insn, address, 2, &value)) return;
        else dst = (uint16_t)value;
        int adjust = (dst & 3u) < (src & 3u);
        if (adjust) {
            dst = (uint16_t)((dst & ~3u) | (src & 3u));
            if (direct) {
                uint64_t *r = gpr(state, d->modrm & 7u);
                *r = (*r & ~UINT64_C(0xffff)) | dst;
            } else if (access_guest(insn, address, &dst, 2, ACCESS_WRITE)) {
                return;
            }
        }
        set_flag(state, FLAG_ZF, adjust);
        state->saved_rip = insn->next;
        return;
    }
    case 0xc4: case 0xc5: { // LES, LDS r32, m16:32
        unsigned width = operand_width(d);
        uint64_t address = x86_insn_operand_address(d, insn->raw, state, insn->next), offset, selector;
        if (read_value(insn, address, width, &offset) || read_value(insn, address + width, 2, &selector) ||
            load_segment(insn, selector, op == 0xc4 ? 0 : 3))
            return;
        uint64_t *reg = gpr(state, (d->modrm >> 3) & 7u);
        *reg = width == 2 ? (*reg & ~UINT64_C(0xffff)) | offset : offset;
        state->saved_rip = insn->next;
        return;
    }
    case 0xc8: { // ENTER imm16, imm8 with a nesting level above 1 (the translation does 0 and 1)
        uint16_t size;
        memcpy(&size, insn->raw + d->imm_pos, 2);
        unsigned level = insn->raw[d->imm_pos + 2] & 31u;
        // In the order the CPU goes: each frame pointer is read after the pushes before it, which
        // it may be (the old frame pointer near the stack's top reads what was just pushed).
        uint32_t ebp = (uint32_t)state->saved_rbp, esp = (uint32_t)x86_guest_rsp(state);
        esp -= 4;
        if (access_guest(insn, esp, &ebp, 4, ACCESS_WRITE)) return;
        uint32_t frame_ptr = esp;
        for (unsigned i = 1; i < level; ++i) {
            uint32_t value;
            if (read_guest(insn, (uint32_t)(ebp - 4 * i), &value, 4)) return;
            esp -= 4;
            if (access_guest(insn, esp, &value, 4, ACCESS_WRITE)) return;
        }
        if (level) {
            esp -= 4;
            if (access_guest(insn, esp, &frame_ptr, 4, ACCESS_WRITE)) return;
        }
        state->saved_rbp = frame_ptr;
        x86_set_guest_rsp(state, (uint32_t)(esp - size));
        state->saved_rip = insn->next;
        return;
    }
    default:
        invalid_opcode(insn);
        return;
    }
}

// FNSTENV (D9 /6) and FNSAVE (DD /6), 14 or 28 and 94 or 108 bytes: the CPU stores the thread
// state's x87 environment, its instruction pointer the guest's (x86_shadow_guest_fip), and then masks
// the exceptions (FNSTENV) or initializes the FPU (FNSAVE), which the thread state then has, once
// the guest's memory took the image. Of a guest of AMD's: XRSTOR loads FOP, FIP and FDP whatever
// ES is (refactor/37-ir.md, 11.6), FCS and FDS are the guest's (amd_x87_selectors), and FNSTENV
// leaves the pointers to the thread state, which the CPU's XSAVE may not store.
static void store_fpu_environment(Insn *insn) {
    X86ThreadState *state = insn->state;
    int save = insn->d.opcode == 0xdd, o16 = insn->d.has_66;
    size_t size = save ? (o16 ? 94 : 108) : (o16 ? 14 : 28);
    uint64_t address = x86_insn_operand_address(&insn->d, insn->raw, state, insn->next);
    x86_shadow_guest_fip(state);
    _Alignas(64) unsigned char after[X86_XSAVE_BYTES];
    unsigned char image[108];
    memcpy(after, x86_xsave_area(state), X86_XSAVE_BYTES);
    uint32_t mxcsr, mask_low = (uint32_t)state->xsave_mask, mask_high = (uint32_t)(state->xsave_mask >> 32);
#define STORE_AS(insn_text)                                                                                     \
    __asm__ volatile("stmxcsr %[m]\n\tmov %[ml], %%eax\n\tmov %[mh], %%edx\n\txrstor64 (%[img])\n\t" insn_text  \
                     " (%[out])\n\tmov %[ml], %%eax\n\tmov %[mh], %%edx\n\txsave64 (%[img])\n\tfninit\n\tldmxcsr %[m]" \
                     : [m] "+m"(mxcsr)                                                                          \
                     : [img] "r"(after), [out] "r"(image), [ml] "r"(mask_low), [mh] "r"(mask_high)             \
                     : "eax", "edx", "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", \
                       "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "st", "st(1)",     \
                       "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)")
#define FX_STORE_AS(insn_text)                                                                                  \
    __asm__ volatile("stmxcsr %[m]\n\tfxrstor64 (%[img])\n\t" insn_text " (%[out])\n\tfxsave64 (%[img])\n\t"       \
                     "fninit\n\tldmxcsr %[m]"                                                                    \
                     : [m] "+m"(mxcsr)                                                                          \
                     : [img] "r"(after), [out] "r"(image)                                                       \
                     : "memory", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", \
                       "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "st", "st(1)", "st(2)", "st(3)",  \
                       "st(4)", "st(5)", "st(6)", "st(7)")
    // A host without XSAVE (emulating_xsave): FXRSTOR and FXSAVE, of x87 and SSE, which are all
    // FNSTENV and FNSAVE see and change.
    if (emulating_xsave(state)) {
        if (save && o16) FX_STORE_AS(".byte 0x66\n\tfnsave");
        else if (save) FX_STORE_AS("fnsave");
        else if (o16) FX_STORE_AS(".byte 0x66\n\tfnstenv");
        else FX_STORE_AS("fnstenv");
    } else if (save && o16) STORE_AS(".byte 0x66\n\tfnsave");
    else if (save) STORE_AS("fnsave");
    else if (o16) STORE_AS(".byte 0x66\n\tfnstenv");
    else STORE_AS("fnstenv");
#undef STORE_AS
#undef FX_STORE_AS
    if (guest_amd(state)) {
        // FOP, FIP and FDP the image's, which XRSTOR loaded, but not from the CPU: an AMD CPU
        // loses them while FSW.ES is clear whenever the host kernel saves its registers
        // (shadow_entry.S, x86_save_vector).
        const unsigned char *held = x86_xsave_area(state);
        uint64_t held_bv;
        memcpy(&held_bv, held + 512, 8);
        if (held_bv & 1 && !(held[2] & 0x80)) {
            uint16_t fop;
            memcpy(&fop, held + 6, 2);
            fop &= 0x7ff;
            if (o16) {
                memcpy(image + 6, held + 8, 2);
                memcpy(image + 10, held + 16, 2);
            } else {
                memcpy(image + 12, held + 8, 4);
                memcpy(image + 18, &fop, 2);
                memcpy(image + 20, held + 16, 4);
            }
        }
        uint16_t fcs, fds;
        amd_x87_selectors(state, &fcs, &fds);
        memcpy(image + (o16 ? 8 : 16), &fcs, 2);
        memcpy(image + (o16 ? 12 : 24), &fds, 2);
    }
    if (access_guest(insn, address, image, size, ACCESS_WRITE)) return;
    uint64_t state_bv;
    memcpy(&state_bv, x86_xsave_area(state) + 512, 8);
    if (!save && state_bv & 1) keep_x87_pointers(state, after, x86_xsave_area(state), 1);
    memcpy(x86_xsave_area(state), after, X86_XSAVE_BYTES);
    state->saved_rip = insn->next;
}

// PUSHF and POPF with the guest's TF (X86ThreadState.guest_tf): 16 bits with 66, else 32 in 32-bit
// code and 64 in 64-bit code. POPF changes the flags a user may (USER_FLAGS) and TF, of which a
// 16-bit one has the low 16; PUSHF's image has RF and VM clear.
static void push_or_pop_flags(Insn *insn, int pop) {
    X86ThreadState *state = insn->state;
    unsigned width = insn->d.has_66 ? 2 : in_compat(state) ? 4 : 8;
    uint64_t value = 0;
    if (pop) {
        if (read_guest(insn, stack_address(state, x86_guest_rsp(state)), &value, width)) return;
        uint64_t mask = (uint64_t)USER_FLAGS | RFLAGS_TF;
        if (width == 2) mask &= 0xffff;
        state->saved_rflags = (state->saved_rflags & ~mask) | (value & mask & ~(uint64_t)(RFLAGS_TF | RFLAGS_AC));
        state->guest_tf = (value & RFLAGS_TF) != 0;
        if (mask & RFLAGS_AC) state->guest_ac = (value & RFLAGS_AC) != 0;
        x86_set_guest_rsp(state, stack_address(state, x86_guest_rsp(state) + width));
    } else {
        value = (state->saved_rflags & ~(uint64_t)(RFLAGS_RF | RFLAGS_VM)) | (state->guest_tf ? RFLAGS_TF : 0) |
                (state->guest_ac ? RFLAGS_AC : 0);
        uint64_t rsp = stack_address(state, x86_guest_rsp(state) - width);
        if (access_guest(insn, rsp, &value, width, ACCESS_WRITE)) return;
        x86_set_guest_rsp(state, rsp);
    }
    state->saved_rip = insn->next;
}

// Whether the instruction has a LOCK prefix, which none of the system instructions may have.
static int locked(const Insn *insn) { return memchr(insn->raw, 0xf0, insn->d.prefix_end) != NULL; }

// X86_SYSTEM_FETCH: the instruction at `rip` as the CPU fetches it, from up to 15 bytes of
// executable guest memory, across mappings. Longer than 15 bytes: #GP(0), before the CPU looks at
// what the bytes are; on a CPU that fetches the 16th byte first (guest_cpu_x86_fetches_16th_byte),
// a page fault there where it cannot be executed. Cut short: a page fault at the first byte that
// cannot be executed, as Linux reports it (x86_cpu_fetch_fault says the same for the IR's).
// Invalid: #UD, as the translator's ud2 would be. Else the memory after it became executable, or
// changed, since the translation: translated again, alone, from what is there now
// (X86ThreadState.single_rip, the engine's translate_locked), which decodes it as here (decode.h: a
// decode does not depend on the bytes after the instruction), so that it does not come back here.
static void fetch_instruction(Insn *insn, uint64_t rip) {
    X86ThreadState *state = insn->state;
    const GuestMemory *memory = x86_shadow_host(state)->memory;
    int compat = in_compat(state);
    size_t fetched = guest_cpu_x86_fetches_16th_byte(&x86_shadow_host(state)->policy.cpu) ? 16 : 15;
    lock_memory(state);
    size_t n = guest_memory_prefix(memory, (GuestAddress){rip}, fetched, GUEST_EXEC);
    if (n) guest_memory_read(memory, rip, insn->raw, n);
    int access = n < fetched ? guest_memory_access_at(memory, rip + n) : 0;
    unlock_memory(state);
    insn->rip = rip;
    unsigned mode = x86_shadow_decode_mode(x86_shadow_host(state), compat);
    int status = x86_decode_as(insn->raw, n < 15 ? n : 15, &insn->d, mode);
    if (status == X86_DECODE_TOO_LONG && n < fetched) status = X86_DECODE_CUT; // the 16th byte's fault
    if (status == X86_DECODE_TOO_LONG) {
        general_protection_error(insn, 0);
    } else if (status == X86_DECODE_CUT) {
        state->saved_rip = rip;
        x86_shadow_raise(state, (X86ShadowSignal){.signal = LINUX_SIGSEGV,
                                                  .code = access < 0 ? LINUX_SEGV_MAPERR : LINUX_SEGV_ACCERR,
                                                  .address = rip + n, .has_trap = 1, .trapno = 14,
                                                  .error = 0x14u | (access > 0 ? 1u : 0u)});
    } else if (status) {
        invalid_opcode(insn); // what is there now is no instruction (or none the translator takes)
    } else {
        state->saved_rip = rip;
        state->single_rip = compat ? x86_compat_id(rip) : rip;
    }
}

void x86_shadow_system(X86ThreadState *state, uint64_t guest_rip, uint64_t info) {
    Insn insn = {.state = state};
    X86SystemOp op = (X86SystemOp)x86_trap_op(info);
    if (op == X86_SYSTEM_FETCH) {
        fetch_instruction(&insn, guest_rip);
        return;
    }
    if (decode_at(&insn, guest_rip, x86_trap_length(info), op)) {
        // The code changed since it was translated (or went away): start over at the instruction.
        state->saved_rip = guest_rip;
        return;
    }
    // LOCK where it may not be: #UD, which the CPU raises when it decodes the instruction.
    if (locked(&insn)) {
        invalid_opcode(&insn);
        return;
    }
    switch (op) {
    case X86_SYSTEM_INT: interrupt(&insn); return;
    case X86_SYSTEM_INT1: raise_at(&insn, LINUX_SIGTRAP, LINUX_TRAP_BRKPT, insn.next, 1); return; // send_sigtrap
    case X86_SYSTEM_SYSENTER: general_protection(&insn); return;
    case X86_SYSTEM_FAR_CALL: far_call_or_jump(&insn, 1); return;
    case X86_SYSTEM_FAR_JMP: far_call_or_jump(&insn, 0); return;
    case X86_SYSTEM_FAR_CALL_PTR: far_pointer(&insn, 1); return;
    case X86_SYSTEM_FAR_JMP_PTR: far_pointer(&insn, 0); return;
    case X86_SYSTEM_COMPAT: compat_instruction(&insn); return;
    case X86_SYSTEM_RETF: far_return(&insn); return;
    case X86_SYSTEM_IRET: interrupt_return(&insn); return;
    case X86_SYSTEM_SEGMENT_BRANCH: segment_branch(&insn); return;
    case X86_SYSTEM_SEGMENT_STRING: segment_string(&insn); return;
    case X86_SYSTEM_SEGMENT: segment(&insn); return;
    case X86_SYSTEM_FSGSBASE: base_instruction(&insn); return;
    case X86_SYSTEM_RDPKRU: protection_keys(&insn, 0); return;
    case X86_SYSTEM_WRPKRU: protection_keys(&insn, 1); return;
    case X86_SYSTEM_XRSTOR: restore_extended_state(&insn); return;
    case X86_SYSTEM_XSAVE: store_extended_state(&insn); return;
    case X86_SYSTEM_FPENV: store_fpu_environment(&insn); return;
    case X86_SYSTEM_PUSHF: push_or_pop_flags(&insn, 0); return;
    case X86_SYSTEM_POPF: push_or_pop_flags(&insn, 1); return;
    default: invalid_opcode(&insn); return;
    }
}
