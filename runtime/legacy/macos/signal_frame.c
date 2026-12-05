#include "signal_frame.h"
#include "../core/signal.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { NZCV = 0xf0000000u, FPSIMD_MAGIC = 0x46508001u, SA_RESTORER = 0x04000000u, SROP_COOKIE_OFF = 112 };

static _Thread_local KernelSropCookieStack srop_cookies;

void darwin_signal_reset_cookies(void) {
    kernel_srop_reset(&srop_cookies);
}

typedef struct {
    uint32_t magic, size, fpsr, fpcr;
    __uint128_t registers[32];
} LinuxFPSIMD;

typedef struct {
    int32_t number, error, code, padding, pid;
    uint32_t uid;
    unsigned char rest[104];
} LinuxSignalInfo;

typedef struct {
    uint64_t fault, registers[31], sp, pc, pstate;
    _Alignas(16) unsigned char contexts[4096];
} LinuxArm64Machine;

typedef struct {
    uint64_t flags, link, alternate_sp;
    uint32_t alternate_flags, padding;
    uint64_t alternate_size, mask;
    unsigned char reserved_mask[120];
    LinuxArm64Machine machine;
} LinuxArm64UserContext;

typedef struct {
    LinuxSignalInfo info;
    LinuxArm64UserContext context;
    uint64_t unwind_fp, unwind_lr;
} LinuxSignalFrame;

_Static_assert(sizeof(LinuxSignalInfo) == 128 && sizeof(LinuxFPSIMD) == 528 &&
               offsetof(LinuxSignalFrame, context.machine) == 304 &&
               offsetof(LinuxSignalFrame, context.machine.contexts) == 592 &&
               offsetof(LinuxSignalFrame, unwind_fp) == 4688, "Linux ARM64 signal frame");

static int can_execute(const GuestMemory *memory, uint64_t address) {
    return !(address & 3) && guest_memory_access_prefix(memory, (GuestAddress){address}, 4, GUEST_EXEC) == 4;
}

int darwin_signal_on_altstack(uint64_t sp, const LinuxStackT *altstack) {
    if (!altstack || (altstack->ss_flags & LINUX_SS_DISABLE) || !altstack->ss_size) return 0;
    return sp >= altstack->ss_sp && sp - altstack->ss_sp < altstack->ss_size;
}

int darwin_signal_enter_ex(const GuestMemory *memory, _STRUCT_MCONTEXT64 *state, uint64_t x18,
                           int number, const LinuxSigAction *action, uint64_t previous_mask,
                           GuestAddress restorer, const LinuxSignalfdSiginfo *siginfo,
                           const LinuxStackT *altstack) {
    _STRUCT_ARM_THREAD_STATE64 *cpu = &state->__ss;
    uint64_t orig_sp = __darwin_arm_thread_state64_get_sp(*cpu);
    uint64_t frame_top = orig_sp;
    int on_alt = darwin_signal_on_altstack(orig_sp, altstack);
    if ((action->flags & LINUX_SA_ONSTACK) && altstack && !(altstack->ss_flags & LINUX_SS_DISABLE) &&
        !on_alt && altstack->ss_size >= sizeof(LinuxSignalFrame)) {
        frame_top = altstack->ss_sp + altstack->ss_size;
    }
    uint64_t return_pc = action->flags & SA_RESTORER ? action->restorer : restorer.value;
    if (!can_execute(memory, action->handler) || !can_execute(memory, return_pc) || frame_top < sizeof(LinuxSignalFrame))
        return -1;
    GuestAddress address = {(frame_top - sizeof(LinuxSignalFrame)) & ~UINT64_C(15)};
    if (guest_memory_access_prefix(memory, address, sizeof(LinuxSignalFrame), GUEST_WRITE) != sizeof(LinuxSignalFrame))
        return -1;
    LinuxSignalFrame *frame = guest_memory_data(memory, address.value);
    memset(frame, 0, sizeof(*frame));
    frame->info = (LinuxSignalInfo){
        .number = number,
        .code = siginfo ? siginfo->ssi_code : LINUX_SI_USER,
        .pid = siginfo && siginfo->ssi_pid ? (int32_t)siginfo->ssi_pid : getpid(),
        .uid = siginfo ? siginfo->ssi_uid : guest_effective_uid(),
    };
    if (siginfo && siginfo->ssi_ptr) {
        memcpy(frame->info.rest, &siginfo->ssi_ptr, sizeof(siginfo->ssi_ptr));
    } else if (siginfo && siginfo->ssi_int) {
        int32_t v = siginfo->ssi_int;
        memcpy(frame->info.rest, &v, sizeof(v));
    }
    if (altstack && !(altstack->ss_flags & LINUX_SS_DISABLE)) {
        frame->context.alternate_sp = altstack->ss_sp;
        frame->context.alternate_size = altstack->ss_size;
        frame->context.alternate_flags = on_alt ? LINUX_SS_ONSTACK : 0u;
    } else {
        frame->context.alternate_flags = LINUX_SS_DISABLE;
    }
    frame->context.mask = previous_mask;
    uint64_t raw_cookie = 0;
    arc4random_buf(&raw_cookie, sizeof(raw_cookie));
    uint64_t cookie = kernel_srop_push(&srop_cookies, address.value, raw_cookie);
    memcpy(frame->context.reserved_mask + SROP_COOKIE_OFF, &cookie, sizeof(cookie));
    LinuxArm64Machine *machine = &frame->context.machine;
    memcpy(machine->registers, cpu->__x, sizeof(cpu->__x));
    machine->registers[18] = x18;
    machine->registers[29] = frame->unwind_fp = __darwin_arm_thread_state64_get_fp(*cpu);
    machine->registers[30] = frame->unwind_lr = __darwin_arm_thread_state64_get_lr(*cpu);
    machine->sp = orig_sp;
    machine->pc = __darwin_arm_thread_state64_get_pc(*cpu);
    machine->pstate = cpu->__cpsr & NZCV;
    LinuxFPSIMD vector = {.magic = FPSIMD_MAGIC, .size = sizeof(vector),
        .fpsr = state->__ns.__fpsr, .fpcr = state->__ns.__fpcr};
    memcpy(vector.registers, state->__ns.__v, sizeof(vector.registers));
    memcpy(machine->contexts, &vector, sizeof(vector));

    cpu->__x[0] = (uint64_t)number;
    if (action->flags & LINUX_SA_SIGINFO) {
        cpu->__x[1] = address.value + offsetof(LinuxSignalFrame, info);
        cpu->__x[2] = address.value + offsetof(LinuxSignalFrame, context);
    }
    __darwin_arm_thread_state64_set_sp(*cpu, address.value);
    __darwin_arm_thread_state64_set_fp(*cpu, address.value + offsetof(LinuxSignalFrame, unwind_fp));
    __darwin_arm_thread_state64_set_lr_fptr(*cpu, (void (*)(void))return_pc);
    __darwin_arm_thread_state64_set_pc_fptr(*cpu, (void (*)(void))action->handler);
    return 0;
}

int darwin_signal_enter(const GuestMemory *memory, _STRUCT_MCONTEXT64 *state, uint64_t x18,
                        int number, const LinuxSigAction *action, uint64_t previous_mask,
                        GuestAddress restorer) {
    return darwin_signal_enter_ex(memory, state, x18, number, action, previous_mask, restorer, NULL, NULL);
}

int darwin_signal_return(const GuestMemory *memory, _STRUCT_MCONTEXT64 *state, uint64_t *x18, uint64_t *mask) {
    _STRUCT_ARM_THREAD_STATE64 *cpu = &state->__ss;
    GuestAddress address = {__darwin_arm_thread_state64_get_sp(*cpu)};
    if ((address.value & 15) ||
        guest_memory_access_prefix(memory, address, offsetof(LinuxSignalFrame, unwind_fp), GUEST_READ) !=
            offsetof(LinuxSignalFrame, unwind_fp)) return -1;
    LinuxSignalFrame frame;
    memcpy(&frame, guest_memory_data(memory, address.value), offsetof(LinuxSignalFrame, unwind_fp));
    uint64_t cookie = 0;
    memcpy(&cookie, frame.context.reserved_mask + SROP_COOKIE_OFF, sizeof(cookie));
    if (kernel_srop_verify_and_pop(&srop_cookies, address.value, cookie) != 0)
        return -1;
    const LinuxArm64Machine *machine = &frame.context.machine;
    LinuxFPSIMD vector;
    memcpy(&vector, machine->contexts, sizeof(vector));
    if (vector.magic != FPSIMD_MAGIC || vector.size != sizeof(vector) ||
        !can_execute(memory, machine->pc) || (machine->sp & 15) || machine->sp < 16 ||
        guest_memory_access_prefix(memory, (GuestAddress){machine->sp - 16}, 16, GUEST_WRITE) != 16 ||
        (machine->pstate & ~(uint64_t)NZCV))
        return -1;
    *mask = frame.context.mask;
    memcpy(state->__ns.__v, vector.registers, sizeof(vector.registers));
    state->__ns.__fpsr = vector.fpsr;
    state->__ns.__fpcr = vector.fpcr;
    uint64_t host_x18 = cpu->__x[18];
    memcpy(cpu->__x, machine->registers, sizeof(cpu->__x));
    cpu->__x[18] = host_x18;
    *x18 = machine->registers[18];
    cpu->__cpsr = (cpu->__cpsr & ~NZCV) | (uint32_t)machine->pstate;
    __darwin_arm_thread_state64_set_fp(*cpu, machine->registers[29]);
    __darwin_arm_thread_state64_set_lr_fptr(*cpu, (void (*)(void))machine->registers[30]);
    __darwin_arm_thread_state64_set_sp(*cpu, machine->sp);
    __darwin_arm_thread_state64_set_pc_fptr(*cpu, (void (*)(void))machine->pc);
    return 0;
}
