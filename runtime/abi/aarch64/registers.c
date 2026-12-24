// registers.h.

#include "abi/aarch64/registers.h"
#include "abi/aarch64/context.h"

GuestAarch64Registers guest_aarch64_registers(GuestContext *regs) {
    return (GuestAarch64Registers){.x = regs->x, .sp = &regs->sp, .pc = &regs->pc, .pstate = &regs->pstate};
}
