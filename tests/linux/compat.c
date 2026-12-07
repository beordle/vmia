// 32-bit code in a 64-bit process (compatibility mode, CS 0x23), as Wine's WoW64 runs Windows
// programs: a far branch to the 32-bit code segment, 32-bit code, and a far branch back to 0x33.
// Each case is 32-bit code that computes a value; the program prints one line per case. The host
// kernel runs it natively, which gives the expected lines (tests/linux/run.sh compares them with the
// worker's). Built as a static, fixed-address program: its code and data lie below 4 GiB, where
// 32-bit code reaches them.
//
//   compat            every case
//   compat CASE...    only those
//   compat list       the cases' names

#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

// compat_enter(fn, stack): runs the 32-bit function `fn` on the 32-bit stack ending at `stack`,
// with DS and ES the user data segment, and returns the EAX it leaves with. The function ends with
// `ljmp $0x33, $compat_back`. Callee-saved registers and RSP wait in compat_saved meanwhile.
extern uint32_t compat_enter(uint32_t fn, uint32_t stack);
uint64_t compat_saved[8];
uint32_t compat_arg; // the case's argument, which 32-bit code reads at its absolute address
uint32_t compat_table[4];
uint8_t compat_buffer[256];

__asm__(
    ".text\n"
    ".globl compat_enter\n"
    "compat_enter:\n"
    " mov %rbx, compat_saved(%rip)\n mov %rbp, compat_saved+8(%rip)\n mov %r12, compat_saved+16(%rip)\n"
    " mov %r13, compat_saved+24(%rip)\n mov %r14, compat_saved+32(%rip)\n mov %r15, compat_saved+40(%rip)\n"
    " mov %rsp, compat_saved+48(%rip)\n"
    " mov $0x2b, %eax\n mov %eax, %ds\n mov %eax, %es\n"
    " mov %esi, %esp\n"
    " pushq $0x23\n push %rdi\n lretq\n"
    "compat_back:\n"
    " mov compat_saved+48(%rip), %rsp\n"
    " mov compat_saved(%rip), %rbx\n mov compat_saved+8(%rip), %rbp\n mov compat_saved+16(%rip), %r12\n"
    " mov compat_saved+24(%rip), %r13\n mov compat_saved+32(%rip), %r14\n mov compat_saved+40(%rip), %r15\n"
    " mov %eax, %eax\n ret\n"

    ".code32\n"
    // Arithmetic, INC and DEC (REX bytes in 64-bit mode), PUSH and POP, CALL and RET.
    "c32_arith:\n"
    " xor %eax, %eax\n mov $100, %ecx\n mov $7, %ebx\n"
    "1: add %ecx, %eax\n inc %ebx\n imul %ebx, %eax\n dec %ecx\n push %eax\n push %ecx\n call 2f\n"
    " pop %ecx\n pop %edx\n xor %edx, %eax\n test %ecx, %ecx\n jnz 1b\n"
    " ljmp $0x33, $compat_back\n"
    "2: mov 4(%esp), %edx\n rol $3, %eax\n adc %edx, %eax\n setc %dl\n movzbl %dl, %edx\n add %edx, %eax\n ret\n"

    // PUSHA and POPA, PUSHF and POPF, ENTER and LEAVE, RET imm16 (stdcall).
    "c32_stack:\n"
    " mov $0x11, %eax\n mov $0x22, %ecx\n mov $0x33, %edx\n mov $0x44, %ebx\n mov $0x55, %ebp\n"
    " mov $0x66, %esi\n mov $0x77, %edi\n"
    " pusha\n xor %eax, %eax\n xor %ebx, %ebx\n popa\n"
    " pushf\n stc\n popf\n"
    // PUSH r/m and POP r/m with register operands (FF /6, 8F /0), which JITs emit: PUSH ESP pushes
    // ESP as it was, and POP ESP leaves ESP the value popped.
    " push %eax\n push %ecx\n push %edx\n mov $0x1234, %eax\n .byte 0xff, 0xf0\n .byte 0x8f, 0xc1\n"
    " mov %esp, %edx\n .byte 0xff, 0xf4\n .byte 0x8f, 0xc4\n sub %esp, %edx\n add %edx, %ecx\n"
    " mov %ecx, compat_buffer\n pop %edx\n pop %ecx\n pop %eax\n add compat_buffer, %eax\n"
    " push $5\n push $9\n call 3f\n"
    // ENTER with a nesting level above 1 from a frame at the stack's top: each frame pointer it
    // copies is read after the pushes before it, so it reads what it just pushed.
    " push %ebp\n mov %esp, %ebp\n enter $0, $3\n"
    " add (%esp), %eax\n add 4(%esp), %eax\n add 8(%esp), %eax\n add 12(%esp), %eax\n"
    " sub %ebp, %eax\n sub %ebp, %eax\n sub %ebp, %eax\n sub %ebp, %eax\n leave\n pop %ebp\n"
    " add %ecx, %eax\n add %edx, %eax\n add %ebx, %eax\n add %ebp, %eax\n add %esi, %eax\n add %edi, %eax\n"
    " ljmp $0x33, $compat_back\n"
    "3: enter $8, $0\n mov 8(%ebp), %eax\n imul 12(%ebp), %eax\n mov %eax, -4(%ebp)\n mov -4(%ebp), %eax\n leave\n ret $8\n"

    // Indirect CALL and JMP through memory and registers, and a jump table.
    "c32_indirect:\n"
    " movl $4f, compat_table\n movl $5f, compat_table+4\n movl $6f, compat_table+8\n"
    " xor %eax, %eax\n mov $3, %esi\n"
    "7: dec %esi\n js 8f\n call *compat_table(,%esi,4)\n jmp 7b\n"
    "8: mov $compat_table, %ebx\n mov 4(%ebx), %ecx\n call *%ecx\n jmp *8(%ebx)\n"
    "4: add $1, %eax\n ret\n"
    "5: shl $4, %eax\n ret\n"
    "6: cmp $0x100, %eax\n jb 9f\n ljmp $0x33, $compat_back\n"
    "9: add $0x1000, %eax\n ret\n"

    // String instructions, with ESI, EDI and ECX.
    "c32_string:\n"
    " cld\n mov $compat_buffer, %edi\n mov $0x01020304, %eax\n mov $16, %ecx\n rep stosl\n"
    " mov $compat_buffer, %esi\n mov $compat_buffer+64, %edi\n mov $64, %ecx\n rep movsb\n"
    " mov $compat_buffer, %esi\n mov $compat_buffer+64, %edi\n mov $64, %ecx\n repe cmpsb\n"
    " mov %ecx, %eax\n mov $compat_buffer+127, %edi\n std\n mov $0xaa, %al\n mov $8, %ecx\n rep stosb\n cld\n"
    " movzbl compat_buffer+120, %edx\n add %edx, %eax\n mov %edi, %edx\n sub $compat_buffer, %edx\n add %edx, %eax\n"
    " mov %eax, %ecx\n mov $compat_buffer, %ebx\n mov $3, %al\n xlat\n movzbl %al, %eax\n add %ecx, %eax\n"
    " ljmp $0x33, $compat_back\n"

    // Instructions 64-bit mode does not have: DAA, DAS, AAA, AAS, AAM, AAD, and CBW, CWDE, CDQ,
    // BSWAP, XCHG, CMPXCHG8B, LOCK XADD.
    "c32_legacy:\n"
    " mov $0x19, %al\n add $0x28, %al\n daa\n mov %al, %bl\n mov $0x52, %al\n sub $0x27, %al\n das\n"
    " mov %al, %bh\n mov $0x0009, %ax\n add $0x08, %al\n aaa\n shl $16, %eax\n mov %bx, %ax\n"
    " mov %eax, %esi\n mov $0x0002, %ax\n sub $0x05, %al\n aas\n movzwl %ax, %eax\n add %eax, %esi\n"
    " mov $0x4f, %al\n aam\n movzwl %ax, %eax\n add %eax, %esi\n mov $0x0507, %ax\n aad\n movzwl %ax, %eax\n"
    " add %eax, %esi\n mov $0x80, %al\n cbw\n cwde\n cdq\n add %edx, %esi\n bswap %esi\n"
    " movl $0x1234, compat_table\n movl $0, compat_table+4\n mov $0x1234, %eax\n xor %edx, %edx\n"
    " mov $0x5678, %ebx\n mov $0x9a, %ecx\n cmpxchg8b compat_table\n mov compat_table, %eax\n add %eax, %esi\n"
    " mov $3, %eax\n lock xadd %eax, compat_table+4\n add compat_table+4, %eax\n add %esi, %eax\n"
    " xchg %eax, %esi\n xchg %esi, %eax\n"
    " ljmp $0x33, $compat_back\n"

    // x87 and SSE.
    "c32_float:\n"
    " movl $3, compat_table\n fildl compat_table\n fldpi\n fmulp\n fsqrt\n movl $1000, compat_table\n"
    " fimull compat_table\n fistpl compat_table\n mov compat_table, %eax\n"
    " cvtsi2sd %eax, %xmm0\n mulsd %xmm0, %xmm0\n cvttsd2si %xmm0, %edx\n add %edx, %eax\n"
    " ljmp $0x33, $compat_back\n"

    // A loop with LOOP and JECXZ, the address of the next instruction through CALL and POP, and
    // ESP as a base.
    "c32_loop:\n"
    " xor %eax, %eax\n mov $10, %ecx\n"
    "1: add %ecx, %eax\n loop 1b\n jecxz 2f\n mov $-1, %eax\n"
    "2: call 3f\n"
    "3: pop %edx\n sub $3b, %edx\n add %edx, %eax\n push $0x40\n add (%esp), %eax\n add $4, %esp\n"
    " ljmp $0x33, $compat_back\n"

    // Through FS, a TLS descriptor that set_thread_area made (compat_fs, in compat_arg).
    "c32_fs:\n"
    " mov compat_arg, %eax\n mov %eax, %fs\n mov %fs:4, %eax\n add %fs:0, %eax\n"
    " xor %ecx, %ecx\n mov %ecx, %fs\n"
    " ljmp $0x33, $compat_back\n"

    // A fault in 32-bit code: the 64-bit handler sees CS 0x23 and the faulting EIP, and goes on at
    // c32_fault_resume (compat_fault).
    "c32_fault:\n"
    " mov $0x1234, %eax\n mov $0x5678, %ebx\n"
    ".globl c32_fault_at\n"
    "c32_fault_at: movl $1, 16\n"
    " mov $-1, %eax\n"
    ".globl c32_fault_resume\n"
    "c32_fault_resume: add %ebx, %eax\n"
    " ljmp $0x33, $compat_back\n"

    // Code the program writes and then runs (a JIT's).
    "c32_smc:\n"
    " mov compat_arg, %ebx\n"
    " movb $0xb8, (%ebx)\n movl $41, 1(%ebx)\n movb $0xc3, 5(%ebx)\n call *%ebx\n mov %eax, %esi\n"
    " movl $42, 1(%ebx)\n call *%ebx\n add %esi, %eax\n"
    " ljmp $0x33, $compat_back\n"

    // 32-bit code that calls 64-bit code and back (Wine's system calls go so): a far call to 0x33,
    // where the 64-bit code returns with a 32-bit far return.
    "c32_call64:\n"
    " mov $5, %eax\n lcall $0x33, $c64_double\n lcall $0x33, $c64_double\n"
    " ljmp $0x33, $compat_back\n"
    ".code64\n"
    "c64_double:\n mov %eax, %eax\n shl $33, %rax\n shr $32, %rax\n lretl\n"
    // The same through an m16:32 operand at an absolute address (FF 2D disp32, mod 00 r/m 101,
    // which has no base register in 32-bit code), as Wine's WoW64 thunks branch: a far call, then a
    // far jump back to compat_back, with EBP holding a value that must not count in the address.
    ".code32\n"
    "c32_far_mem:\n"
    " mov $0x1000, %ebp\n mov $3, %eax\n"
    " movl $c64_double, compat_table\n movw $0x33, compat_table+4\n lcall *compat_table\n"
    " movl $compat_back, compat_table+8\n movw $0x33, compat_table+12\n ljmp *compat_table+8\n"
    ".code64\n");

extern char c32_arith[], c32_stack[], c32_indirect[], c32_string[], c32_legacy[], c32_float[], c32_loop[],
    c32_fs[], c32_fault[], c32_fault_at[], c32_fault_resume[], c32_smc[], c32_call64[], c32_far_mem[];

static uint32_t stack_top;

static uint32_t run32(const char *fn) {
    return compat_enter((uint32_t)(uintptr_t)fn, stack_top);
}

// set_thread_area through the 32-bit system call table (Wine's alloc_fs_sel does it so): a TLS
// descriptor for `base`, and its selector.
static uint32_t tls_selector(uint32_t base) {
    struct { uint32_t entry, base, limit, flags; } *desc = (void *)(uintptr_t)(stack_top - 64);
    desc->entry = (uint32_t)-1;
    desc->base = base;
    desc->limit = 0xfffff;
    desc->flags = 0x51; // seg_32bit, limit_in_pages, useable
    long result;
    __asm__ volatile("int $0x80" : "=a"(result) : "a"(243), "b"((uint32_t)(uintptr_t)desc) : "memory");
    if (result) return 0;
    return desc->entry * 8 + 3;
}

static void case_fs(void) {
    static uint32_t block[2] = {0x100, 0x23};
    uint32_t selector = tls_selector((uint32_t)(uintptr_t)block);
    if (!selector) {
        printf("fs set_thread_area failed\n");
        return;
    }
    __asm__ volatile("" ::: "memory");
    compat_arg = selector;
    printf("fs %#x\n", run32(c32_fs));
}

static volatile int fault_seen;
static void on_segv(int signal, siginfo_t *info, void *context) {
    (void)signal;
    ucontext_t *uc = context;
    greg_t *g = uc->uc_mcontext.gregs;
    uint16_t cs = (uint16_t)g[REG_CSGSFS];
    printf("fault signal cs %#x eip at %d addr %#lx eax %#lx ebx %#lx\n", cs,
           g[REG_RIP] == (greg_t)(uintptr_t)c32_fault_at, (unsigned long)(uintptr_t)info->si_addr,
           (unsigned long)g[REG_RAX], (unsigned long)g[REG_RBX]);
    g[REG_RIP] = (greg_t)(uintptr_t)c32_fault_resume;
    fault_seen = 1;
}

static void case_fault(void) {
    struct sigaction action = {.sa_sigaction = on_segv, .sa_flags = SA_SIGINFO}, old;
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, &old);
    uint32_t value = run32(c32_fault);
    sigaction(SIGSEGV, &old, NULL);
    printf("fault %#x seen %d\n", value, fault_seen);
}

static void case_smc(void) {
    unsigned char *code = mmap(NULL, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT,
                               -1, 0);
    if (code == MAP_FAILED) {
        printf("smc mmap failed\n");
        return;
    }
    compat_arg = (uint32_t)(uintptr_t)code;
    printf("smc %u\n", run32(c32_smc));
    munmap(code, 4096);
}

static const struct {
    const char *name;
    const char *fn;
    void (*run)(void);
} cases[] = {
    {"arith", c32_arith, NULL},     {"stack", c32_stack, NULL},   {"indirect", c32_indirect, NULL},
    {"string", c32_string, NULL},   {"legacy", c32_legacy, NULL}, {"float", c32_float, NULL},
    {"loop", c32_loop, NULL},       {"fs", NULL, case_fs},        {"fault", NULL, case_fault},
    {"smc", NULL, case_smc},        {"call64", c32_call64, NULL}, {"far_mem", c32_far_mem, NULL},
};

static void run_case(size_t i) {
    if (cases[i].run) cases[i].run();
    else printf("%s %#x\n", cases[i].name, run32(cases[i].fn));
    fflush(stdout);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    size_t count = sizeof(cases) / sizeof(cases[0]);
    if (argc > 1 && !strcmp(argv[1], "list")) {
        for (size_t i = 0; i < count; ++i) printf("%s\n", cases[i].name);
        return 0;
    }
    void *stack = mmap(NULL, 1 << 16, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (stack == MAP_FAILED) {
        perror("mmap");
        return 1;
    }
    stack_top = (uint32_t)(uintptr_t)stack + (1 << 16) - 256;
    for (size_t i = 0; i < count; ++i) {
        int wanted = argc == 1;
        for (int a = 1; a < argc; ++a) wanted |= !strcmp(argv[a], cases[i].name);
        if (wanted) run_case(i);
    }
    printf("DONE\n");
    return 0;
}
