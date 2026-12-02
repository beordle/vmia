#include "signal_frame.h"

#include <string.h>
#include <unistd.h>

enum { NZCV = 0xf0000000u, FPSIMD_MAGIC = 0x46508001u, SA_RESTORER = 0x04000000u };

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
    return !(address & 3) && guest_memory_prefix(memory, (GuestAddress){address}, 4, GUEST_EXEC) == 4;
}

int darwin_signal_enter(const GuestMemory *memory, _STRUCT_MCONTEXT64 *state, uint64_t x18,
                        int number, const LinuxSigAction *action, uint64_t previous_mask,
                        GuestAddress restorer) {
    _STRUCT_ARM_THREAD_STATE64 *cpu = &state->__ss;
    uint64_t sp = __darwin_arm_thread_state64_get_sp(*cpu);
    uint64_t return_pc = action->flags & SA_RESTORER ? action->restorer : restorer.value;
    if (!can_execute(memory, action->handler) || !can_execute(memory, return_pc) || sp < sizeof(LinuxSignalFrame))
        return -1;
    GuestAddress address = {(sp - sizeof(LinuxSignalFrame)) & ~UINT64_C(15)};
    if (guest_memory_prefix(memory, address, sizeof(LinuxSignalFrame), GUEST_WRITE) != sizeof(LinuxSignalFrame))
        return -1;
    LinuxSignalFrame *frame = (void *)(uintptr_t)address.value;
    memset(frame, 0, sizeof(*frame));
    frame->info = (LinuxSignalInfo){.number = number, .pid = getpid(), .uid = GUEST_DEFAULT_UID};
    frame->context.alternate_flags = 2; // SS_DISABLE
    frame->context.mask = previous_mask;
    LinuxArm64Machine *machine = &frame->context.machine;
    memcpy(machine->registers, cpu->__x, sizeof(cpu->__x));
    machine->registers[18] = x18;
    machine->registers[29] = frame->unwind_fp = __darwin_arm_thread_state64_get_fp(*cpu);
    machine->registers[30] = frame->unwind_lr = __darwin_arm_thread_state64_get_lr(*cpu);
    machine->sp = sp;
    machine->pc = __darwin_arm_thread_state64_get_pc(*cpu);
    machine->pstate = cpu->__cpsr & NZCV;
    LinuxFPSIMD vector = {.magic = FPSIMD_MAGIC, .size = sizeof(vector),
        .fpsr = state->__ns.__fpsr, .fpcr = state->__ns.__fpcr};
    memcpy(vector.registers, state->__ns.__v, sizeof(vector.registers));
    memcpy(machine->contexts, &vector, sizeof(vector));

    cpu->__x[0] = (uint64_t)number;
    if (action->flags & 4) { // SA_SIGINFO
        cpu->__x[1] = (uintptr_t)&frame->info;
        cpu->__x[2] = (uintptr_t)&frame->context;
    }
    __darwin_arm_thread_state64_set_sp(*cpu, address.value);
    __darwin_arm_thread_state64_set_fp(*cpu, (uintptr_t)&frame->unwind_fp);
    __darwin_arm_thread_state64_set_lr_fptr(*cpu, (void (*)(void))return_pc);
    __darwin_arm_thread_state64_set_pc_fptr(*cpu, (void (*)(void))action->handler);
    return 0;
}

int darwin_signal_return(const GuestMemory *memory, _STRUCT_MCONTEXT64 *state, uint64_t *x18, uint64_t *mask) {
    _STRUCT_ARM_THREAD_STATE64 *cpu = &state->__ss;
    GuestAddress address = {__darwin_arm_thread_state64_get_sp(*cpu)};
    if ((address.value & 15) ||
        guest_memory_prefix(memory, address, offsetof(LinuxSignalFrame, unwind_fp), GUEST_READ) !=
            offsetof(LinuxSignalFrame, unwind_fp)) return -1;
    LinuxSignalFrame frame;
    memcpy(&frame, (const void *)(uintptr_t)address.value, offsetof(LinuxSignalFrame, unwind_fp));
    const LinuxArm64Machine *machine = &frame.context.machine;
    LinuxFPSIMD vector;
    memcpy(&vector, machine->contexts, sizeof(vector));
    if (vector.magic != FPSIMD_MAGIC || vector.size != sizeof(vector) ||
        !can_execute(memory, machine->pc) || (machine->sp & 15) || machine->sp < 16 ||
        guest_memory_prefix(memory, (GuestAddress){machine->sp - 16}, 16, GUEST_WRITE) != 16 ||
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
