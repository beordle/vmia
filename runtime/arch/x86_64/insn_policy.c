#include "insn_policy.h"

#include <cpuid.h>
#include <stdlib.h>
#include <string.h>

static const char *const class_names[X86_INSN_CLASS_COUNT] = {"cpuid", "rdtsc", "rdtscp", "rdrand", "rdseed",
                                                               "xgetbv"};
static const char *const action_names[] = {"run", "emulate", "forbid"};
static const char *const register_names[] = {"eax", "ebx", "ecx", "edx"};

static int lookup(const char *const *names, size_t count, const char *word, size_t length) {
    for (size_t i = 0; i < count; ++i)
        if (strlen(names[i]) == length && !memcmp(names[i], word, length)) return (int)i;
    return -1;
}

// LEAF:SUBLEAF:REG:MASK
static int parse_override(const char *text, size_t length, int set, X86CpuidOverride *out) {
    char buffer[96];
    if (length >= sizeof(buffer)) return -1;
    memcpy(buffer, text, length);
    buffer[length] = 0;
    char *cursor = buffer, *end;
    unsigned long long leaf = strtoull(cursor, &end, 0);
    if (end == cursor || *end != ':' || leaf > UINT32_MAX) return -1;
    cursor = end + 1;
    unsigned long long subleaf = strtoull(cursor, &end, 0);
    if (end == cursor || *end != ':' || subleaf > UINT32_MAX) return -1;
    cursor = end + 1;
    char *colon = strchr(cursor, ':');
    if (!colon) return -1;
    int reg = lookup(register_names, 4, cursor, (size_t)(colon - cursor));
    if (reg < 0) return -1;
    cursor = colon + 1;
    unsigned long long mask = strtoull(cursor, &end, 0);
    if (end == cursor || *end || mask > UINT32_MAX) return -1;
    *out = (X86CpuidOverride){.leaf = (uint32_t)leaf, .subleaf = (uint32_t)subleaf, .reg = (uint8_t)reg,
                              .clear = set ? 0 : (uint32_t)mask, .set = set ? (uint32_t)mask : 0};
    return 0;
}

const char *x86_insn_policy_parse(const char *text, X86InsnPolicy *policy) {
    memset(policy, 0, sizeof(*policy));
    while (text && *text) {
        const char *comma = strchr(text, ',');
        size_t length = comma ? (size_t)(comma - text) : strlen(text);
        const char *equals = memchr(text, '=', length);
        if (!equals) return "an instruction policy item has no '='";
        size_t key = (size_t)(equals - text), value = length - key - 1;
        int cls = lookup(class_names, X86_INSN_CLASS_COUNT, text, key);
        if (cls >= 0) {
            int action = lookup(action_names, 3, equals + 1, value);
            if (action < 0) return "an instruction policy action must be run, emulate or forbid";
            policy->actions[cls] = (uint8_t)action;
        } else if ((key == 11 && !memcmp(text, "cpuid-clear", 11)) || (key == 9 && !memcmp(text, "cpuid-set", 9))) {
            if (policy->cpuid_count == X86_CPUID_OVERRIDES) return "too many CPUID overrides";
            if (parse_override(equals + 1, value, key == 9, &policy->cpuid[policy->cpuid_count]))
                return "a CPUID override must be LEAF:SUBLEAF:REG:MASK";
            ++policy->cpuid_count;
        } else {
            return "unknown instruction class in the instruction policy";
        }
        text = comma ? comma + 1 : NULL;
    }
    // Overrides change what emulated CPUID reports: they need CPUID emulated.
    if (policy->cpuid_count && policy->actions[X86_INSN_CPUID] == X86_INSN_RUN)
        policy->actions[X86_INSN_CPUID] = X86_INSN_EMULATE;
    return NULL;
}

void x86_insn_policy_set_cpu(X86InsnPolicy *policy, const GuestCpuModel *cpu, const GuestIsaPolicy *isa) {
    policy->cpu = *cpu;
    policy->isa = *isa;
    if (cpu->baseline == GUEST_CPU_HOST) return;
    if (policy->actions[X86_INSN_CPUID] == X86_INSN_RUN) policy->actions[X86_INSN_CPUID] = X86_INSN_EMULATE;
    if (policy->actions[X86_INSN_XGETBV] == X86_INSN_RUN) policy->actions[X86_INSN_XGETBV] = X86_INSN_EMULATE;
}

const char *x86_insn_policy_choose_cpu(X86InsnPolicy *policy, GuestCpuBaseline baseline, GuestCpuModel *cpu) {
    GuestIsaPolicy isa;
    const char *message = guest_isa_choose(&x86_isa_translator, baseline, cpu, &isa, NULL);
    if (!message) x86_insn_policy_set_cpu(policy, cpu, &isa);
    return message;
}

int x86_insn_policy_is_default(const X86InsnPolicy *policy) {
    for (size_t i = 0; i < X86_INSN_CLASS_COUNT; ++i)
        if (policy->actions[i] != X86_INSN_RUN) return 0;
    return 1;
}

int x86_insn_policy_supported(const X86InsnPolicy *policy, const X86InsnHost *host) {
    const uint8_t *a = policy->actions;
    if ((a[X86_INSN_RDTSC] == X86_INSN_EMULATE || a[X86_INSN_RDTSCP] == X86_INSN_EMULATE) && !host->read_tsc)
        return 0;
    if ((a[X86_INSN_RDRAND] == X86_INSN_EMULATE || a[X86_INSN_RDSEED] == X86_INSN_EMULATE) && !host->random)
        return 0;
    return 1;
}

int x86_insn_classify(unsigned map, unsigned opcode, int has_modrm, unsigned modrm) {
    if (map != 1) return -1;
    switch (opcode) {
    case 0xa2: return X86_INSN_CPUID;
    case 0x31: return X86_INSN_RDTSC;
    case 0x01: return !has_modrm ? -1 : modrm == 0xf9 ? X86_INSN_RDTSCP : modrm == 0xd0 ? X86_INSN_XGETBV : -1;
    case 0xc7: // register forms of group 9: /6 RDRAND, /7 RDSEED
        if (!has_modrm || modrm >> 6 != 3) return -1;
        if (((modrm >> 3) & 7) == 6) return X86_INSN_RDRAND;
        if (((modrm >> 3) & 7) == 7) return X86_INSN_RDSEED;
        return -1;
    default: return -1;
    }
}

X86SystemOp x86_insn_system(const X86Decoded *d) {
    if (d->has_vex) return X86_SYSTEM_NONE;
    unsigned group = (d->modrm >> 3) & 7u;
    int memory = d->has_modrm && d->modrm >> 6 != 3;
    if (d->map == 0) {
        if ((d->has_fs || d->has_gs) && !d->compat &&
            ((d->opcode >= 0xa0 && d->opcode <= 0xa7) || (d->opcode >= 0xaa && d->opcode <= 0xaf) ||
             (d->opcode >= 0x6c && d->opcode <= 0x6f) || d->opcode == 0xd7))
            return X86_SYSTEM_SEGMENT_STRING;
        switch (d->opcode) {
        case 0x9a: return d->compat ? X86_SYSTEM_FAR_CALL_PTR : X86_SYSTEM_NONE;
        case 0xea: return d->compat ? X86_SYSTEM_FAR_JMP_PTR : X86_SYSTEM_NONE;
        case 0xcd: return X86_SYSTEM_INT;
        case 0xf1: return X86_SYSTEM_INT1;
        case 0xca: case 0xcb: return X86_SYSTEM_RETF;
        case 0xcf: return X86_SYSTEM_IRET;
        case 0xff: // the register forms raise #UD on the CPU
            if (memory && (d->has_fs || d->has_gs) && (group == 2 || group == 4))
                return X86_SYSTEM_SEGMENT_BRANCH;
            if (memory && group == 3) return X86_SYSTEM_FAR_CALL;
            if (memory && group == 5) return X86_SYSTEM_FAR_JMP;
            return X86_SYSTEM_NONE;
        case 0x8c: case 0x8e: return X86_SYSTEM_SEGMENT;
        case 0xd9: case 0xdd: return memory && group == 6 ? X86_SYSTEM_FPENV : X86_SYSTEM_NONE;
        default: return X86_SYSTEM_NONE;
        }
    }
    if (d->map == 2) {
        // Intel USER_MSR: URDMSR (F2 0F 38 F8), UWRMSR (F3 0F 38 F8).
        if (d->opcode == 0xf8 && (d->pp == X86_PP_F2 || d->pp == X86_PP_F3)) return X86_SYSTEM_FORBIDDEN;
        return X86_SYSTEM_NONE;
    }
    if (d->map != 1) return X86_SYSTEM_NONE;
    switch (d->opcode) {
    case 0x05: return X86_SYSTEM_NONE; // SYSCALL: the translator's own exit
    case 0x07: case 0x34: case 0x35: return X86_SYSTEM_SYSENTER;
    case 0xa1: case 0xa9: return X86_SYSTEM_SEGMENT; // POP FS, POP GS
    case 0xb4: case 0xb5: return memory ? X86_SYSTEM_SEGMENT : X86_SYSTEM_NONE; // LFS, LGS
    case 0x01:
        if (!d->has_modrm) return X86_SYSTEM_NONE;
        // Intel UINTR: UIRET, TESTUI, CLUI, STUI (F3 0F 01 EC..EF)
        if (d->pp == X86_PP_F3 && d->modrm >= 0xecu && d->modrm <= 0xefu) return X86_SYSTEM_FORBIDDEN;
        if (d->pp == X86_PP_F3 || d->pp == X86_PP_F2) return X86_SYSTEM_NONE;
        if (d->modrm == 0xee) return X86_SYSTEM_RDPKRU;
        if (d->modrm == 0xef) return X86_SYSTEM_WRPKRU;
        return X86_SYSTEM_NONE;
    case 0xae:
        if (!d->has_modrm) return X86_SYSTEM_NONE;
        if (!memory && group <= 3 && d->pp == X86_PP_F3) return X86_SYSTEM_FSGSBASE;
        // Every XRSTOR, also with a prefix the CPU would refuse: the engine refuses it.
        if (memory && group == 5 && d->pp != X86_PP_F3) return X86_SYSTEM_XRSTOR;
        return X86_SYSTEM_NONE;
    case 0xc7:
        // Intel UINTR SENDUIPI (F3 0F C7 /6 reg)
        if (!memory && group == 6 && d->pp == X86_PP_F3) return X86_SYSTEM_FORBIDDEN;
        return X86_SYSTEM_NONE;
    default: return X86_SYSTEM_NONE;
    }
}

int x86_insn_xsave_family(const X86Decoded *d) {
    if (d->map != 1 || d->has_vex || !d->has_modrm || (d->modrm >> 6) == 3 || d->pp != X86_PP_NONE) return 0;
    unsigned group = (d->modrm >> 3) & 7u;
    if (d->opcode == 0xae) return group == 4 || group == 6;
    if (d->opcode == 0xc7) return group == 3 || group == 4 || group == 5;
    return 0;
}

uint64_t x86_insn_operand_address(const X86Decoded *d, const unsigned char *raw, const X86ThreadState *state,
                                  uint64_t next_rip) {
    uint64_t regs[16]; // in encoding order, as below, RSP the guest's
    memcpy(regs, &state->saved_rax, sizeof regs);
    regs[4] = x86_guest_rsp(state);
    int64_t disp = 0;
    if (d->disp_size == 1) disp = (int8_t)raw[d->disp_pos];
    else if (d->disp_size == 4) { int32_t d32; memcpy(&d32, raw + d->disp_pos, 4); disp = d32; }
    uint64_t address;
    if (d->is_rip_rel) {
        address = next_rip + (uint64_t)disp;
    } else {
        address = (uint64_t)disp;
        unsigned mod = d->modrm >> 6;
        if (d->has_sib) {
            unsigned base = (d->sib & 7u) | ((d->ext & 1u) << 3);
            unsigned index = ((d->sib >> 3) & 7u) | ((d->ext & 2u) << 2);
            if (!(mod == 0 && (base & 7u) == 5)) address += regs[base];
            if (index != 4) address += regs[index] << (d->sib >> 6);
        } else if (!(mod == 0 && (d->modrm & 7u) == 5)) { // 32-bit code's [disp32] has no base
            address += regs[(d->modrm & 7u) | ((d->ext & 1u) << 3)];
        }
    }
    if (d->has_67) address = (uint32_t)address;
    if (d->has_fs) address += state->fs_base;
    if (d->has_gs) address += state->gs_base;
    // 32-bit code's addresses, the segment's base included, wrap at 4 GiB.
    if (d->compat) address = (uint32_t)address;
    return address;
}

// The saved general registers are in encoding order: RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8..R15.
static uint64_t *saved_register(X86ThreadState *state, unsigned index) { return &state->saved_rax + index; }

static void set_edx_eax(X86ThreadState *state, uint64_t value) {
    state->saved_rax = (uint32_t)value;
    state->saved_rdx = value >> 32;
}

static int emulate_cpuid(const X86InsnPolicy *policy, X86ThreadState *state) {
    uint32_t leaf = (uint32_t)state->saved_rax, subleaf = (uint32_t)state->saved_rcx;
    unsigned out[4] = {0};
    __cpuid_count(leaf, subleaf, out[0], out[1], out[2], out[3]);
    // The features the host runs, which its CPUID may not say (Rosetta 2: abi/cpu_model.h).
    guest_host_cpu_x86_cpuid(guest_host_cpu(), leaf, subleaf, out);
    guest_cpu_x86_cpuid(&policy->cpu, leaf, subleaf, out);
    for (size_t i = 0; i < policy->cpuid_count; ++i) {
        const X86CpuidOverride *o = &policy->cpuid[i];
        if (o->leaf != leaf || o->subleaf != subleaf) continue;
        out[o->reg] = (out[o->reg] & ~o->clear) | o->set;
    }
    state->saved_rax = out[0];
    state->saved_rbx = out[1];
    state->saved_rcx = out[2];
    state->saved_rdx = out[3];
    return 0;
}

// XGETBV 0 (XCR0, as the host's record has it: a host that runs no XGETBV, Rosetta 2's, has one
// too) and 1 (XINUSE, when the host has it); the host's would fault on any other.
static int emulate_xgetbv(const X86InsnPolicy *policy, X86ThreadState *state) {
    uint32_t index = (uint32_t)state->saved_rcx;
    if (index > 1) return -1;
    const GuestHostCpu *cpu = guest_host_cpu();
    if (index == 1 && (cpu->xsave_emulated || !(cpu->model.words[GUEST_CPU_X86_XSAVE] & 4u))) return -1; // XGETBV1
    uint64_t host = cpu->model.words[GUEST_CPU_X86_XCR0];
    if (index == 1) {
        uint32_t low, high;
        __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(index));
        host = (uint64_t)high << 32 | low;
    }
    uint64_t value;
    if (guest_cpu_x86_xgetbv(&policy->cpu, index, host, &value)) return -1;
    set_edx_eax(state, value);
    return 0;
}

static int emulate_random(const X86InsnHost *host, uint64_t info, X86ThreadState *state) {
    uint64_t value = 0;
    unsigned width = (info >> 20) & 3u;
    size_t bytes = width == X86_TRAP_WIDTH_64 ? 8 : width == X86_TRAP_WIDTH_16 ? 2 : 4;
    if (host->random(&value, bytes)) return -1;
    uint64_t *reg = saved_register(state, (info >> 16) & 15u);
    if (width == X86_TRAP_WIDTH_16) *reg = (*reg & ~UINT64_C(0xffff)) | value;
    else *reg = value; // a 32-bit destination is zero-extended
    // CF=1 (a value is ready); OF, SF, ZF, AF and PF are cleared.
    state->saved_rflags = (state->saved_rflags & ~(uint64_t)0x8d5) | 1u;
    return 0;
}

// POPCNT and LZCNT on the value the translator loaded into the destination register: the result
// replaces it (a 32-bit one zero-extended, a 16-bit one in the low 16 bits only), and the flags
// are set as the CPU sets them. LZCNT leaves OF, SF, AF and PF undefined; they are cleared here.
static int emulate_isa(uint64_t info, X86ThreadState *state) {
    unsigned width = (info >> 20) & 3u;
    unsigned bits = width == X86_TRAP_WIDTH_64 ? 64 : width == X86_TRAP_WIDTH_16 ? 16 : 32;
    uint64_t *reg = saved_register(state, (info >> 16) & 15u);
    uint64_t mask = bits == 64 ? ~UINT64_C(0) : (UINT64_C(1) << bits) - 1;
    uint64_t source = *reg & mask, result;
    enum { CF = 0x1, PF = 0x4, AF = 0x10, ZF = 0x40, SF = 0x80, OF = 0x800 };
    uint64_t flags = 0;
    switch ((X86IsaOp)(info >> 24 & 0xffu)) {
    case X86_ISA_OP_POPCNT:
        result = (uint64_t)__builtin_popcountll(source);
        if (!source) flags |= ZF;
        break;
    case X86_ISA_OP_LZCNT:
        result = source ? (uint64_t)__builtin_clzll(source) - (64 - bits) : bits;
        if (!source) flags |= CF;
        if (!result) flags |= ZF;
        break;
    default: return -1;
    }
    *reg = width == X86_TRAP_WIDTH_16 ? (*reg & ~mask) | result : result;
    state->saved_rflags = (state->saved_rflags & ~(uint64_t)(CF | PF | AF | ZF | SF | OF)) | flags;
    return 0;
}

int x86_insn_emulate(const X86InsnPolicy *policy, const X86InsnHost *host, uint64_t info,
                     X86ThreadState *state) {
    unsigned cls = x86_trap_class(info);
    if (cls == X86_TRAP_ISA_MISSING) return -1;
    if (cls == X86_TRAP_ISA_EMULATE) return emulate_isa(info, state);
    if (cls >= X86_INSN_CLASS_COUNT || policy->actions[cls] != X86_INSN_EMULATE) return -1;
    switch (cls) {
    case X86_INSN_CPUID: return emulate_cpuid(policy, state);
    case X86_INSN_RDTSC: set_edx_eax(state, host->read_tsc()); return 0;
    case X86_INSN_RDTSCP:
        set_edx_eax(state, host->read_tsc());
        state->saved_rcx = 0; // IA32_TSC_AUX: processor 0
        return 0;
    case X86_INSN_RDRAND:
    case X86_INSN_RDSEED: return emulate_random(host, info, state);
    case X86_INSN_XGETBV: return emulate_xgetbv(policy, state);
    default: return -1;
    }
}
