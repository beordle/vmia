// A breakpoint instruction (AArch64's BRK, AArch32's BKPT in A32 and T32) as the program's SIGTRAP
// handler sees it: Linux leaves the pc at the instruction and si_addr is its address, so a handler
// that wants to go on steps over it itself. Prints the same line under the worker and qemu-user.
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <ucontext.h>

#if defined(__aarch64__)
#define BREAK "brk #7"
#define STEP 4
#define PC(context) ((context)->uc_mcontext.pc)
#else
#define BREAK "bkpt #7"
#ifdef __thumb__
#define STEP 2
#define THUMB ".thumb_func\n"
#else
#define STEP 4
#endif
#define PC(context) ((context)->uc_mcontext.arm_pc)
#endif
#ifndef THUMB
#define THUMB
#endif

#if defined(__aarch64__)
#define REST "    mov w0, #42\n    ret\n"
#else
#define REST "    mov r0, #42\n    bx lr\n"
#endif
__asm__(".text\n.balign 4\n.globl broken\n.type broken,%function\n" THUMB "broken:\n"
        "    " BREAK "\n" REST);
int broken(void);

static volatile sig_atomic_t traps;
static volatile uintptr_t pc, address;
static volatile int code;

static void on_trap(int signal, siginfo_t *info, void *context) {
    (void)signal;
    ++traps;
    pc = (uintptr_t)PC((ucontext_t *)context);
    address = (uintptr_t)info->si_addr;
    code = info->si_code;
    PC((ucontext_t *)context) = pc + STEP;
}

int main(void) {
    struct sigaction action = {.sa_sigaction = on_trap, .sa_flags = SA_SIGINFO};
    if (sigaction(SIGTRAP, &action, NULL)) return 2;
    uintptr_t at = (uintptr_t)broken & ~(uintptr_t)1; // a T32 function's address has bit 0
    for (int i = 0; i < 3; ++i) {
        int value = broken();
        printf("trap %d: pc %+ld, si_addr %+ld, code %d, returned %d\n", (int)traps, (long)(pc - at),
               (long)(address - at), code, value);
    }
    return 0;
}
