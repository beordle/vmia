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
//   compat bcd-table  DAA, DAS, AAA, AAS, AAM and AAD over all their inputs, one line each: what the
//                     bcd case hashes, for working out a CPU's undefined flags

#define _GNU_SOURCE
#include <sched.h>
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
// The bcd case: AX and FLAGS after each of the inputs (bcd_input).
enum { BCD_INPUTS = 8192 };
uint32_t compat_bcd_out[BCD_INPUTS];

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

    // What the modes case goes back and forth to: a loop with two ways through it, and nothing much.
    "c32_step:\n"
    " mov compat_arg, %eax\n mov $3, %ecx\n"
    "1: lea 1(%eax,%eax,4), %eax\n test $0x10, %al\n jz 2f\n rol $5, %eax\n"
    "2: loop 1b\n"
    " ljmp $0x33, $compat_back\n"
    "c32_turn:\n"
    " mov compat_arg, %eax\n not %eax\n ljmp $0x33, $compat_back\n"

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

    // The x87's selectors as FNSTENV stores them: FDS after an operand through CS (an override), SS
    // (an ESP base), DS and ES (an override), a byte each in EAX, and FCS in compat_table+8.
    // Intel's are 0 (CPUID's FPU CS and FPU DS deprecated), AMD's the segments.
    "c32_x87_selectors:\n"
    " fninit\n movl $0, compat_table\n movl $0, compat_table+4\n"
    " fldl %cs:compat_table\n fnstenv compat_buffer\n mov compat_buffer+24, %eax\n shl $8, %eax\n"
    " push $0\n push $0\n fldl (%esp)\n add $8, %esp\n fnstenv compat_buffer\n or compat_buffer+24, %al\n shl $8, %eax\n"
    " fldl compat_table\n fnstenv compat_buffer\n or compat_buffer+24, %al\n shl $8, %eax\n"
    " fldl %es:compat_table\n fnstenv compat_buffer\n or compat_buffer+24, %al\n"
    " movzwl compat_buffer+16, %ecx\n mov %ecx, compat_table+8\n fninit\n"
    " ljmp $0x33, $compat_back\n"

    // DAA, DAS, AAA, AAS, AAM or AAD (the routine at compat_arg: the instruction and RET) on each
    // input i (bcd_input): AL i's low byte; CF its bit 8, AF bit 9; SF, ZF, PF and OF all set with
    // bit 10; AH 0, 0x7f, 0x80 or 0xff by bits 11 and 12. AX and FLAGS after it go to
    // compat_bcd_out[i].
    "c32_bcd:\n"
    " mov compat_arg, %ebx\n mov $compat_bcd_out, %edi\n xor %esi, %esi\n"
    "1: mov %esi, %eax\n mov %esi, %edx\n shr $11, %edx\n and $3, %edx\n movb c32_bcd_ah(%edx), %ah\n"
    " mov $2, %edx\n test $0x100, %esi\n jz 2f\n or $1, %edx\n"
    "2: test $0x200, %esi\n jz 3f\n or $0x10, %edx\n"
    "3: test $0x400, %esi\n jz 4f\n or $0x8c4, %edx\n"
    "4: push %edx\n popf\n call *%ebx\n pushf\n pop %edx\n"
    " mov %ax, (%edi)\n mov %dx, 2(%edi)\n add $4, %edi\n inc %esi\n cmp $8192, %esi\n jb 1b\n"
    " ljmp $0x33, $compat_back\n"
    "c32_bcd_ah: .byte 0x00, 0x7f, 0x80, 0xff\n"
    "c32_daa: daa\n ret\n"
    "c32_das: das\n ret\n"
    "c32_aaa: aaa\n ret\n"
    "c32_aas: aas\n ret\n"
    "c32_aam: aam\n ret\n"
    "c32_aad: aad\n ret\n"
    "c32_aam_c8: aam $0xc8\n ret\n"
    "c32_aad_12: aad $0x12\n ret\n"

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
    // PUSH of each segment register with a 32-bit operand, into slots that held 0xa5a5a5a5: the
    // selector goes in as the CPU's vendor puts it (Intel's CPUs with a 16-bit store, leaving the
    // upper half; AMD's zero-extended). Bit i of the result is set when the upper half of the i-th
    // slot from the top (GS first) is 0, bits 8 up are the sum of the selectors.
    "c32_push_selector:\n"
    " sub $24, %esp\n mov $0xa5a5a5a5, %eax\n mov %eax, (%esp)\n mov %eax, 4(%esp)\n mov %eax, 8(%esp)\n"
    " mov %eax, 12(%esp)\n mov %eax, 16(%esp)\n mov %eax, 20(%esp)\n add $24, %esp\n"
    " push %ds\n push %cs\n push %es\n push %ss\n push %fs\n push %gs\n"
    " xor %eax, %eax\n xor %ebx, %ebx\n mov $6, %ecx\n"
    "1: pop %edx\n movzwl %dx, %esi\n add %esi, %ebx\n shr $16, %edx\n cmp $1, %edx\n rcl $1, %eax\n loop 1b\n"
    " shl $8, %ebx\n or %ebx, %eax\n"
    " ljmp $0x33, $compat_back\n"
    ".code64\n");

extern char c32_arith[], c32_stack[], c32_indirect[], c32_string[], c32_legacy[], c32_float[], c32_loop[],
    c32_fs[], c32_fault[], c32_fault_at[], c32_fault_resume[], c32_smc[], c32_call64[], c32_far_mem[],
    c32_x87_selectors[], c32_bcd[], c32_daa[], c32_das[], c32_aaa[], c32_aas[], c32_aam[], c32_aad[],
    c32_aam_c8[], c32_aad_12[], c32_push_selector[],
    c32_step[], c32_turn[];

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

// Into 32-bit code and back again and again, by two functions in turn: translated code goes on in the
// other mode's (refactor/39-aot.md, section 10.19). `rounds=N`: how often.
static unsigned mode_rounds = 20000;
static void case_modes(void) {
    uint32_t sum = 1;
    for (unsigned i = 0; i < mode_rounds; ++i) {
        compat_arg = sum ^ i;
        sum += i % 3 ? run32(c32_step) : run32(c32_turn);
    }
    printf("modes: %u rounds, %#x\n", mode_rounds, sum);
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

// ARCH_SET_FS and ARCH_SET_GS, and the CLONE_SETTLS of a new thread, leave the null selector with the
// base they give: changing the TLS descriptor that FS or GS named before leaves that base alone.
static void case_tls_base(void) {
    enum { SET_GS = 0x1001, SET_FS = 0x1002, GET_FS = 0x1003, GET_GS = 0x1004 };
    static uint64_t base[2], after[2];
    static uint32_t selectors[2], child_selector = ~0u, child_tid;
    static char child_stack[4096] __attribute__((aligned(16)));
    uint32_t selector = tls_selector(0x1000);
    if (!selector) {
        printf("tls_base set_thread_area failed\n");
        return;
    }
    struct { uint32_t entry, base, limit, flags; } *desc = (void *)(uintptr_t)(stack_top - 64);
    *desc = (__typeof__(*desc)){selector >> 3, 0x2000, 0xfffff, 0x51};
    long result;
    // Nothing between the loads and the last ARCH_SET_FS may use thread-local storage.
#define PRCTL "mov $158, %%eax\n syscall\n"
    __asm__ volatile("mov $0x1003, %%edi\n lea %[base], %%rsi\n" PRCTL
                     "mov %[selector], %%fs\n mov %[selector], %%gs\n"
                     "mov $0x1002, %%edi\n mov %[base], %%rsi\n" PRCTL
                     "mov $0x1001, %%edi\n lea %[after], %%rsi\n" PRCTL
                     "mov %%fs, %[fs]\n mov %%gs, %[gs]\n"
                     "mov $243, %%eax\n mov %[desc], %%ebx\n int $0x80\n"
                     "mov $0x1003, %%edi\n lea %[after], %%rsi\n" PRCTL
                     "mov $0x1004, %%edi\n lea 8+%[after], %%rsi\n" PRCTL
                     // a thread of a parent whose FS names the entry: CLONE_VM, FS, FILES, SIGHAND,
                     // THREAD, SYSVSEM, SETTLS, PARENT_SETTID and CHILD_CLEARTID
                     "mov %[selector], %%fs\n"
                     "mov $0x3d0f00, %%edi\n mov %[stack], %%rsi\n lea %[tid], %%rdx\n mov %%rdx, %%r10\n"
                     "mov %[base], %%r8\n mov $56, %%eax\n syscall\n test %%eax, %%eax\n jnz 1f\n"
                     "mov %%fs, %[child]\n xor %%edi, %%edi\n mov $60, %%eax\n syscall\n"
                     "1: mov $0x1002, %%edi\n mov %[base], %%rsi\n" PRCTL
                     : "=&a"(result), [base] "+m"(base), [after] "+m"(after), [fs] "+m"(selectors[0]),
                       [gs] "+m"(selectors[1]), [child] "+m"(child_selector), [tid] "+m"(child_tid)
                     : [selector] "r"(selector), [desc] "r"((uint32_t)(uintptr_t)desc),
                       [stack] "r"(child_stack + sizeof child_stack)
                     : "rbx", "rcx", "rdx", "rsi", "rdi", "r8", "r10", "r11", "memory", "cc");
#undef PRCTL
    while (__atomic_load_n(&child_tid, __ATOMIC_ACQUIRE)) sched_yield();
    __asm__ volatile("mov %0, %%gs" :: "r"(0));
    printf("tls_base %ld selectors %#x %#x, bases %s, %s, thread's selector %#x\n", result, selectors[0] & 0xffff,
           selectors[1] & 0xffff, after[0] == base[0] ? "kept" : "changed",
           after[1] == (uint64_t)(uintptr_t)after ? "kept" : "changed", child_selector & 0xffff);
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

// Page faults of instructions that write to the stack, or read what they then write: which address and
// which error code (a read's or a write's) the CPU gives, with none of the instruction done. ESP or EDX is
// the start of a mapped page; the page below is unmapped for the guest (PROT_NONE), then read-only.
static unsigned long page_fault_code, page_fault_address, page_fault_esp, page_fault_ebp;
static void on_page_fault(int sig, siginfo_t *info, void *context) {
    (void)sig;
    greg_t *g = ((ucontext_t *)context)->uc_mcontext.gregs;
    page_fault_code = (unsigned long)g[REG_ERR], page_fault_address = (unsigned long)(uintptr_t)info->si_addr;
    page_fault_esp = (unsigned long)g[REG_RSP], page_fault_ebp = (unsigned long)g[REG_RBP];
    g[REG_RIP] = (greg_t)(uintptr_t)c32_fault_resume;
    g[REG_RSP] = stack_top; // and on, on a stack that is one
}

static void case_page_fault(void) {
    static const struct { const char *name; uint8_t code[8]; uint8_t size, several; } insns[] = {
        {"push %eax", {0x50}, 1, 0}, {"push %ds", {0x1e}, 1, 0}, {"push %fs", {0x0f, 0xa0}, 2, 0},
        {"pusha", {0x60}, 1, 1}, {"enter $0,$0", {0xc8, 0, 0, 0}, 4, 0},
        {"enter $0,$3", {0xc8, 0, 0, 3}, 4, 1}, {"lcall", {0x9a, 0, 0, 0, 0, 0x23, 0}, 7, 1},
        {"add %eax,-4(%edx)", {0x01, 0x42, 0xfc}, 3, 0}, {"lock incl -4(%edx)", {0xf0, 0xff, 0x42, 0xfc}, 4, 0},
        {"xchg %eax,-4(%edx)", {0x87, 0x42, 0xfc}, 3, 0}, {"shll -8(%edx)", {0xd1, 0x62, 0xf8}, 3, 0},
        {"cmpxchg %ecx,-8(%edx)", {0x0f, 0xb1, 0x4a, 0xf8}, 4, 0}, {"btsl $3,-8(%edx)", {0x0f, 0xba, 0x6a, 0xf8, 3}, 5, 0},
        {"fxsave -512(%edx)", {0x0f, 0xae, 0x82, 0, 0xfe, 0xff, 0xff}, 7, 2},
        {"add %eax,-4098(%edx)", {0x01, 0x82, 0xfe, 0xef, 0xff, 0xff}, 6, 0}, // from the code's page on
        // From a page that may only be read into one of no access.
        {"add %eax,8190(%edx)", {0x01, 0x82, 0xfe, 0x1f, 0, 0}, 6, 0}, {"xchg %eax,8190(%edx)", {0x87, 0x82, 0xfe, 0x1f, 0, 0}, 6, 0},
        {"mov %eax,8190(%edx)", {0x89, 0x82, 0xfe, 0x1f, 0, 0}, 6, 0}, {"mov 8190(%edx),%eax", {0x8b, 0x82, 0xfe, 0x1f, 0, 0}, 6, 0},
        {"arpl %ax,-4(%edx)", {0x63, 0x42, 0xfc}, 3, 0},
        {"mov %al,-1(%edx)", {0x88, 0x42, 0xff}, 3, 0}, {"mov -4(%edx),%eax", {0x8b, 0x42, 0xfc}, 3, 0},
    };
    enum { PAGES = 5 }; // the code, the one that ESP and EDX are the end of, theirs, a read-only one, one of no access
    static char on[16384];
    stack_t alternate = {.ss_sp = on, .ss_size = sizeof on}, none = {.ss_flags = SS_DISABLE};
    struct sigaction action = {.sa_sigaction = on_page_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK}, old;
    uint8_t *page = mmap(NULL, PAGES * 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (page == MAP_FAILED) return;
    uint32_t top = (uint32_t)(uintptr_t)page + 8192;
    memset(page, 1, PAGES * 4096); // there: a page not yet there is absent to the CPU, whatever it allows
    mprotect(page + 3 * 4096, 4096, PROT_READ), mprotect(page + 4 * 4096, 4096, PROT_NONE);
    sigaltstack(&alternate, NULL);
    sigaction(SIGSEGV, &action, &old);
    for (int readable = 0; readable < 2; ++readable) {
        mprotect(page + 4096, 4096, readable ? PROT_READ : PROT_NONE);
        for (size_t i = 0; i < sizeof insns / sizeof *insns; ++i) {
            // mov $top, %esp; mov %esp, %edx; mov $top + 64, %ebp; the instruction; HLT
            uint8_t *at = page;
            uint32_t frame = top + 64;
            *at++ = 0xbc, memcpy(at, &top, 4), at += 4;
            *at++ = 0x89, *at++ = 0xe2;
            *at++ = 0xbd, memcpy(at, &frame, 4), at += 4;
            memcpy(at, insns[i].code, insns[i].size), at += insns[i].size;
            *at = 0xf4;
            page_fault_code = 99, page_fault_address = page_fault_esp = page_fault_ebp = 0;
            compat_enter((uint32_t)(uintptr_t)page, stack_top);
            printf("%s, page %s: code %lu", insns[i].name, readable ? "read-only" : "absent", page_fault_code);
            // An instruction with several pushes may do those above a page it may not write, and of a
            // large operand (2) CPUs say which byte they tried first: the last one, here.
            if (page_fault_code & 4 && page_fault_address && !(insns[i].several && (readable || insns[i].several == 2)))
                printf(" at %ld", (long)(page_fault_address - top));
            printf(", esp %ld ebp %ld\n", (long)(page_fault_esp - top), (long)(page_fault_ebp - top));
        }
    }
    sigaction(SIGSEGV, &old, NULL);
    sigaltstack(&none, NULL);
    munmap(page, PAGES * 4096);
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
} bcd_ops[] = {
    {"daa", c32_daa}, {"das", c32_das}, {"aaa", c32_aaa}, {"aas", c32_aas},
    {"aam", c32_aam}, {"aad", c32_aad}, {"aam_c8", c32_aam_c8}, {"aad_12", c32_aad_12},
};

// Each of the instructions over all its inputs: a hash of AX and of FLAGS' arithmetic flags after
// each, which tells a CPU's undefined flags apart (the SDM leaves OF undefined after DAA and DAS;
// OF, SF, ZF and PF after AAA and AAS; OF, AF and CF after AAM and AAD).
static void case_x87_selectors(void) {
    uint32_t fds = run32(c32_x87_selectors);
    printf("x87_selectors fds %08x fcs %04x\n", fds, compat_table[2]);
}

static void case_bcd(void) {
    for (size_t op = 0; op < sizeof(bcd_ops) / sizeof(bcd_ops[0]); ++op) {
        compat_arg = (uint32_t)(uintptr_t)bcd_ops[op].fn;
        run32(c32_bcd);
        uint64_t hash = UINT64_C(0xcbf29ce484222325);
        for (size_t i = 0; i < BCD_INPUTS; ++i) {
            hash = (hash ^ (compat_bcd_out[i] & 0x08d5ffffu)) * UINT64_C(0x100000001b3);
        }
        printf("bcd %s %016llx\n", bcd_ops[op].name, (unsigned long long)hash);
    }
}

// The bcd case's results themselves: per instruction, one line of each input's AX and arithmetic
// flags (8 hex digits), in the order of the inputs.
static void bcd_table(void) {
    for (size_t op = 0; op < sizeof(bcd_ops) / sizeof(bcd_ops[0]); ++op) {
        compat_arg = (uint32_t)(uintptr_t)bcd_ops[op].fn;
        run32(c32_bcd);
        printf("%s", bcd_ops[op].name);
        for (size_t i = 0; i < BCD_INPUTS; ++i) printf(" %08x", compat_bcd_out[i] & 0x08d5ffffu);
        printf("\n");
    }
}

static const struct {
    const char *name;
    const char *fn;
    void (*run)(void);
} cases[] = {
    {"arith", c32_arith, NULL},     {"stack", c32_stack, NULL},   {"indirect", c32_indirect, NULL},
    {"string", c32_string, NULL},   {"legacy", c32_legacy, NULL}, {"float", c32_float, NULL},
    {"loop", c32_loop, NULL},       {"fs", NULL, case_fs},        {"fault", NULL, case_fault}, {"page_fault", NULL, case_page_fault},
    {"smc", NULL, case_smc},        {"call64", c32_call64, NULL}, {"far_mem", c32_far_mem, NULL},
    {"x87_selectors", NULL, case_x87_selectors}, {"bcd", NULL, case_bcd},
    {"modes", NULL, case_modes},    {"push_selector", c32_push_selector, NULL}, {"tls_base", NULL, case_tls_base},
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
    if (argc > 1 && !strncmp(argv[argc - 1], "rounds=", 7)) mode_rounds = (unsigned)strtoul(argv[--argc] + 7, NULL, 0);
    if (argc > 1 && !strcmp(argv[1], "bcd-table")) {
        bcd_table();
        return 0;
    }
    for (size_t i = 0; i < count; ++i) {
        int wanted = argc == 1;
        for (int a = 1; a < argc; ++a) wanted |= !strcmp(argv[a], cases[i].name);
        if (wanted) run_case(i);
    }
    printf("DONE\n");
    return 0;
}
