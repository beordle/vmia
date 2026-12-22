// Single-stepping with the guest's TF: POPF sets it, each instruction then ends with a SIGTRAP
// (TRAP_TRACE, trapno 1) whose handler returns to the next one, until POPF clears it. The handler
// records where each trap was and what the code had then; the program prints them, in 64-bit code
// and in 32-bit code (compatibility mode, CS 0x23). The host kernel runs it natively, which gives the
// expected lines (tests/linux/run.sh compares them with the worker's). Built static and
// fixed-address (-no-pie): the 32-bit code and its data lie below 4 GiB.
//
// What the code does while it steps: a loop, CALL and RET, PUSHF (whose image has TF), a REP MOVSB
// (the CPU traps after each iteration) and one with an FS source, a system call, and a fault, whose
// SIGSEGV comes instead of the step's trap.

#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

uint64_t step_saved[8];
uint8_t step_buffer[64];
extern char step64[], step64_end[], step64_fault[], step32[], step32_end[];
extern void step_enter32(uint32_t fn, uint32_t stack);

__asm__(".text\n"
        // 64-bit code: TF on, some instructions, TF off.
        ".globl step64\n"
        "step64:\n"
        " push %rbx\n"
        " pushfq\n orq $0x100, (%rsp)\n popfq\n"
        " mov $3, %ecx\n xor %eax, %eax\n"
        "1: add %ecx, %eax\n dec %ecx\n jnz 1b\n"
        " call 2f\n jmp 3f\n"
        "2: lea 7(%rax), %rax\n ret\n"
        "3: pushfq\n pop %rbx\n and $0x100, %ebx\n add %rbx, %rax\n"
        " lea step_buffer(%rip), %rsi\n lea step_buffer+16(%rip), %rdi\n mov $3, %ecx\n rep movsb\n"
        // the same with an FS source (the engine's: X86_SYSTEM_SEGMENT_STRING), FS:0 musl's thread
        // pointer, the FS base
        " mov %fs:0, %rdx\n lea step_buffer(%rip), %rsi\n sub %rdx, %rsi\n lea step_buffer+32(%rip), %rdi\n"
        " mov $3, %ecx\n rep movsb %fs:(%rsi), %es:(%rdi)\n"
        " mov $39, %eax\n syscall\n" // getpid
        " mov $5, %eax\n"
        " pushfq\n andq $~0x100, (%rsp)\n popfq\n"
        " pop %rbx\n ret\n"
        ".globl step64_end\nstep64_end:\n"
        // A fault while stepping: the SIGSEGV, not the step's SIGTRAP.
        ".globl step64_fault\n"
        "step64_fault:\n"
        " pushfq\n orq $0x100, (%rsp)\n popfq\n"
        " nop\n movb $1, 0\n"
        // 32-bit code, entered with a far return, left with a far jump.
        ".globl step_enter32\n"
        "step_enter32:\n"
        " mov %rbx, step_saved(%rip)\n mov %rbp, step_saved+8(%rip)\n mov %r12, step_saved+16(%rip)\n"
        " mov %r13, step_saved+24(%rip)\n mov %r14, step_saved+32(%rip)\n mov %r15, step_saved+40(%rip)\n"
        " mov %rsp, step_saved+48(%rip)\n"
        " mov $0x2b, %eax\n mov %eax, %ds\n mov %eax, %es\n mov %esi, %esp\n"
        " pushq $0x23\n push %rdi\n lretq\n"
        "step_back:\n"
        " mov step_saved+48(%rip), %rsp\n"
        " mov step_saved(%rip), %rbx\n mov step_saved+8(%rip), %rbp\n mov step_saved+16(%rip), %r12\n"
        " mov step_saved+24(%rip), %r13\n mov step_saved+32(%rip), %r14\n mov step_saved+40(%rip), %r15\n"
        " ret\n"
        ".code32\n"
        ".globl step32\n"
        "step32:\n"
        " pushf\n orl $0x100, (%esp)\n popf\n"
        " mov $3, %ecx\n xor %eax, %eax\n"
        "1: add %ecx, %eax\n loop 1b\n"
        " call 2f\n jmp 3f\n"
        "2: lea 7(%eax), %eax\n ret\n"
        "3: pushf\n pop %ebx\n and $0x100, %ebx\n add %ebx, %eax\n"
        " mov $step_buffer, %esi\n mov $step_buffer+16, %edi\n mov $3, %ecx\n rep movsb\n"
        " pushf\n andl $~0x100, (%esp)\n popf\n"
        " ljmp $0x33, $step_back\n"
        ".globl step32_end\nstep32_end:\n"
        ".code64\n");

static struct {
    int count;
    char lines[256][96];
} trace;
static const char *code_base, *code_end;
static sigjmp_buf faulted;

static void on_trap(int sig, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    greg_t *g = uc->uc_mcontext.gregs;
    const char *ip = (const char *)(uintptr_t)g[REG_RIP];
    if (trace.count < 256)
        snprintf(trace.lines[trace.count], sizeof(trace.lines[0]), "sig %d code %d at +%ld addr +%ld trap %ld tf %d eax %#x",
                 sig, info->si_code, (long)(ip - code_base), (long)((const char *)info->si_addr - code_base),
                 (long)g[REG_TRAPNO], (int)(g[REG_EFL] >> 8 & 1), (unsigned)g[REG_RAX]);
    ++trace.count;
    if (sig == SIGSEGV || trace.count > 200 || ip < code_base || ip >= code_end) {
        g[REG_EFL] &= ~(greg_t)0x100; // out of the code: no more steps
        if (sig == SIGSEGV) siglongjmp(faulted, 1);
    }
}

static void show(const char *name) {
    printf("%s: %d traps\n", name, trace.count);
    for (int i = 0; i < trace.count && i < 256; ++i) printf("  %s\n", trace.lines[i]);
    trace.count = 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    static uint8_t altstack[1 << 16];
    stack_t ss = {.ss_sp = altstack, .ss_size = sizeof altstack};
    sigaltstack(&ss, NULL);
    struct sigaction action = {.sa_sigaction = on_trap, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    sigemptyset(&action.sa_mask);
    sigaction(SIGTRAP, &action, NULL);
    sigaction(SIGSEGV, &action, NULL);

    code_base = step64, code_end = step64_end;
    uint64_t result = ((uint64_t(*)(void))(void *)step64)();
    show("step64");
    printf("step64 result %#lx\n", (unsigned long)result);

    code_base = step64_fault, code_end = step64_fault + 64;
    if (!sigsetjmp(faulted, 1)) ((void (*)(void))(void *)step64_fault)();
    show("step64-fault");

    void *stack = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (stack == MAP_FAILED) return 1;
    code_base = step32, code_end = step32_end;
    step_enter32((uint32_t)(uintptr_t)step32, (uint32_t)(uintptr_t)stack + (1 << 16) - 64);
    show("step32");
    printf("DONE\n");
    return 0;
}
