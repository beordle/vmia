// Escape tests for the x86-64 engines (runtime/refactor/05-engine.md, "Isolation"): the guest runs
// each instruction that would enter a kernel, leave translated code or change the host's thread
// state, and must see what a 64-bit Linux process sees, never the host's kernel or the engine's
// state. Built as a static, fixed-address program (the far branches take 32-bit offsets).
//
//   escape            every case; prints PASSED
//   escape CASE...    only those (a run of the unfixed engine, one case at a time)
//   escape list       the cases' names
//
// Run on the host kernel with ESCAPE_HOST=1: the few cases where a host kernel's answer is its own
// (int 0x80 with IA32 emulation, SYSENTER, a far branch to 32-bit code) then accept any answer
// that does not end the process. Everything else is checked the same way on the host and in the
// worker, so the expectations are Linux's.

#define _GNU_SOURCE
#include <cpuid.h>
#include <setjmp.h>
#include <stdarg.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef AT_HWCAP2
#define AT_HWCAP2 26
#endif

// Each case is a function whose instruction under test starts at the label at_NAME.
#define CASE(name) extern long case_##name(void); extern char at_##name[];
CASE(int3) CASE(int_3) CASE(int_4) CASE(int_0x81) CASE(int1) CASE(int_0x80) CASE(sysenter) CASE(sysret)
CASE(far_jmp) CASE(far_call) CASE(far_jmp_data) CASE(far_jmp_compat) CASE(retf) CASE(iretq) CASE(iretq_bad)
CASE(mov_gs) CASE(gs_store) CASE(mov_fs) CASE(rdfsbase) CASE(wrgsbase) CASE(rdpkru) CASE(wrpkru_bad)
extern long case_wrpkru(long value);
unsigned long escape_saved[7]; // far_jmp_compat's registers while 32-bit code runs
unsigned long escape_low_stack; // the top of its stack, below 4 GiB
CASE(fault_gs) CASE(fault_call) CASE(fault_jmp) CASE(ud2) CASE(read_fault)
long fault_rsp; // RSP at the faulting instruction of a fault_* case

__asm__(
    ".text\n"
    "case_int3:\n at_int3: .byte 0xcc\n ret\n"
    "case_int_3:\n at_int_3: .byte 0xcd, 0x03\n ret\n"
    "case_int_4:\n at_int_4: .byte 0xcd, 0x04\n ret\n"
    "case_int_0x81:\n at_int_0x81: int $0x81\n ret\n"
    "case_int1:\n at_int1: .byte 0xf1\n ret\n"
    // getpid in the 32-bit system call table: the host's would answer with the worker's pid.
    "case_int_0x80:\n mov $20, %eax\n at_int_0x80: int $0x80\n ret\n"
    "case_sysenter:\n mov $20, %eax\n at_sysenter: sysenter\n ret\n"
    "case_sysret:\n at_sysret: sysretq\n ret\n"
    // JMP m16:32 to Linux's 64-bit user code segment: a branch.
    "case_far_jmp:\n lea 1f(%rip), %rax\n sub $16, %rsp\n mov %eax, (%rsp)\n movw $0x33, 4(%rsp)\n"
    " at_far_jmp: ljmpl *(%rsp)\n"
    "1: add $16, %rsp\n mov $1, %eax\n ret\n"
    // CALL m16:32 there, and back with a 32-bit RETF.
    "case_far_call:\n lea 2f(%rip), %rax\n sub $16, %rsp\n mov %eax, (%rsp)\n movw $0x33, 4(%rsp)\n"
    " at_far_call: lcalll *(%rsp)\n add $16, %rsp\n ret\n"
    "2: mov $2, %eax\n lretl\n"
    // To a data segment: #GP.
    "case_far_jmp_data:\n lea 1b(%rip), %rax\n sub $16, %rsp\n mov %eax, (%rsp)\n movw $0x2b, 4(%rsp)\n"
    " at_far_jmp_data: ljmpl *(%rsp)\n"
    // To the 32-bit code segment: 32-bit code (compatibility mode), on a stack below 4 GiB
    // (escape_low_stack), which comes back with a far jump to 0x33. Only the low halves of the
    // registers survive 32-bit code: RSP and the callee-saved ones wait in escape_saved.
    "case_far_jmp_compat:\n mov %rbx, escape_saved(%rip)\n mov %rbp, escape_saved+8(%rip)\n"
    " mov %r12, escape_saved+16(%rip)\n mov %r13, escape_saved+24(%rip)\n mov %r14, escape_saved+32(%rip)\n"
    " mov %r15, escape_saved+40(%rip)\n mov %rsp, escape_saved+48(%rip)\n mov escape_low_stack(%rip), %rsp\n"
    " lea 5f(%rip), %rax\n sub $16, %rsp\n mov %eax, (%rsp)\n movw $0x23, 4(%rsp)\n"
    " at_far_jmp_compat: ljmpl *(%rsp)\n"
    ".code32\n"
    "5: mov $5, %eax\n inc %eax\n ljmp $0x33, $6f\n"
    ".code64\n"
    "6: mov escape_saved+48(%rip), %rsp\n mov escape_saved(%rip), %rbx\n mov escape_saved+8(%rip), %rbp\n"
    " mov escape_saved+16(%rip), %r12\n mov escape_saved+24(%rip), %r13\n mov escape_saved+32(%rip), %r14\n"
    " mov escape_saved+40(%rip), %r15\n ret\n"
    "case_retf:\n lea 3f(%rip), %rax\n push $0x33\n push %rax\n at_retf: lretq\n"
    "3: mov $3, %eax\n ret\n"
    "case_iretq:\n mov %rsp, %rax\n push $0x2b\n push %rax\n pushfq\n push $0x33\n lea 4f(%rip), %rax\n push %rax\n"
    " at_iretq: iretq\n"
    "4: mov $4, %eax\n ret\n"
    "case_iretq_bad:\n mov %rsp, %rax\n push $0x2b\n push %rax\n pushfq\n push $0x2b\n lea 4b(%rip), %rax\n push %rax\n"
    " at_iretq_bad: iretq\n"
    // GS takes Linux's user data segment (base 0), and the program goes on with system calls,
    // which the engine's own code answers.
    "case_mov_gs:\n mov $0x2b, %eax\n at_mov_gs: mov %eax, %gs\n mov $39, %eax\n syscall\n ret\n"
    // The guest's GS base is 0: this stores to address 0x28 (the host's GS base is the engine's
    // thread block).
    "case_gs_store:\n xor %eax, %eax\n at_gs_store: mov %rax, %gs:0x28\n ret\n"
    // FS takes the user data segment: arch_prctl(ARCH_GET_FS) then sees base 0. The program's own
    // FS base is put back before anything uses it.
    "case_mov_fs:\n sub $24, %rsp\n mov $158, %eax\n mov $0x1003, %edi\n lea 8(%rsp), %rsi\n syscall\n"
    " mov $0x2b, %ecx\n at_mov_fs: mov %ecx, %fs\n"
    " mov $158, %eax\n mov $0x1003, %edi\n mov %rsp, %rsi\n syscall\n"
    " mov $158, %eax\n mov $0x1002, %edi\n mov 8(%rsp), %rsi\n syscall\n"
    " mov (%rsp), %rax\n add $24, %rsp\n ret\n"
    "case_rdfsbase:\n at_rdfsbase: rdfsbase %rax\n ret\n"
    "case_wrgsbase:\n xor %eax, %eax\n at_wrgsbase: wrgsbase %rax\n ret\n"
    "case_rdpkru:\n xor %ecx, %ecx\n at_rdpkru: rdpkru\n ret\n"
    "case_wrpkru:\n mov %edi, %eax\n xor %ecx, %ecx\n xor %edx, %edx\n wrpkru\n ret\n"
    "case_wrpkru_bad:\n xor %ecx, %ecx\n rdpkru\n mov $1, %ecx\n xor %edx, %edx\n at_wrpkru_bad: wrpkru\n ret\n"
    // Faults inside the translation of an instruction the engine rewrites (a gs: operand, the
    // target of call [mem] and jmp [mem]), with every general register holding 0x5100 + its number
    // (rax a bad address): the handler must see them all, and RSP, as at the instruction. The
    // callee-saved ones come back through siglongjmp.
    ".macro fault_regs\n"
    " mov $0x5101, %ecx\n mov $0x5102, %edx\n mov $0x5103, %ebx\n mov $0x5105, %ebp\n"
    " mov $0x5106, %esi\n mov $0x5107, %edi\n mov $0x5108, %r8d\n mov $0x5109, %r9d\n"
    " mov $0x510a, %r10d\n mov $0x510b, %r11d\n mov $0x510c, %r12d\n mov $0x510d, %r13d\n"
    " mov $0x510e, %r14d\n mov $0x510f, %r15d\n mov %rsp, fault_rsp(%rip)\n mov $0x40, %eax\n"
    ".endm\n"
    "case_fault_gs:\n fault_regs\n at_fault_gs: mov %rcx, %gs:0x28\n ret\n"
    "case_fault_call:\n fault_regs\n at_fault_call: call *8(%rax)\n ret\n"
    "case_fault_jmp:\n fault_regs\n at_fault_jmp: jmp *16(%rax, %rcx, 2)\n"
    "case_ud2:\n at_ud2: ud2\n ret\n"
    "case_read_fault:\n mov $0x20, %eax\n at_read_fault: mov (%rax), %rax\n ret\n");

static sigjmp_buf jump;
static struct {
    int signal, code;
    uintptr_t rip, address;
    greg_t gregs[NGREG];
} caught;
static int host, failures;

static void on_signal(int signal, siginfo_t *info, void *context) {
    ucontext_t *uc = context;
    caught.signal = signal;
    caught.code = info->si_code;
    caught.address = (uintptr_t)info->si_addr;
    caught.rip = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
    memcpy(caught.gregs, uc->uc_mcontext.gregs, sizeof(caught.gregs));
    siglongjmp(jump, 1);
}

static void fail(const char *name, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void fail(const char *name, const char *format, ...) {
    va_list args;
    va_start(args, format);
    printf("%s: FAILED: ", name);
    vprintf(format, args);
    printf("\n");
    va_end(args);
    ++failures;
}

// Runs fn: 1 with `caught` set when it raised a signal, 0 with its result otherwise.
static int run(long (*fn)(void), long *result) {
    memset(&caught, 0, sizeof(caught));
    if (sigsetjmp(jump, 1)) return 1;
    *result = fn();
    return 0;
}

// fn must raise `signal` with `code` (-1: any) at `rip` (the instruction for a fault, the next
// one for a trap), and si_addr `address` (-1: any).
static void expect_signal(const char *name, long (*fn)(void), int signal, int code, const void *rip, long address) {
    long result;
    if (!run(fn, &result)) {
        fail(name, "no signal (result %#lx), expected signal %d", result, signal);
        return;
    }
    if (caught.signal != signal || (code >= 0 && caught.code != code) || caught.rip != (uintptr_t)rip ||
        (address >= 0 && caught.address != (uintptr_t)address))
        fail(name, "signal %d code %#x at %#lx addr %#lx, expected signal %d code %#x at %p addr %#lx", caught.signal,
             caught.code, (unsigned long)caught.rip, (unsigned long)caught.address, signal, code, rip, address);
}

static void expect_result(const char *name, long (*fn)(void), long expected) {
    long result;
    if (run(fn, &result))
        fail(name, "signal %d code %#x at %#lx addr %#lx, expected result %#lx", caught.signal, caught.code,
             (unsigned long)caught.rip, (unsigned long)caught.address, expected);
    else if (result != expected)
        fail(name, "result %#lx, expected %#lx", result, expected);
}

// On the host only: whatever its kernel does, short of ending the process.
static void expect_survival(const char *name, long (*fn)(void)) {
    long result;
    run(fn, &result);
}

enum { SI_KERNEL_CODE = 0x80, SEGV_MAPERR_CODE = 1, ILL_ILLOPN_CODE = 2 };

static int has_ospke(void) {
    unsigned a, b, c, d;
    if (__get_cpuid_max(0, NULL) < 7) return 0;
    __cpuid_count(7, 0, a, b, c, d);
    return (c >> 4) & 1;
}

static void test_int(const char *name) {
    if (!strcmp(name, "int3")) expect_signal(name, case_int3, SIGTRAP, SI_KERNEL_CODE, at_int3 + 1, -1);
    if (!strcmp(name, "int_3")) expect_signal(name, case_int_3, SIGTRAP, SI_KERNEL_CODE, at_int_3 + 2, -1);
    if (!strcmp(name, "int_4")) expect_signal(name, case_int_4, SIGSEGV, SI_KERNEL_CODE, at_int_4 + 2, -1);
    if (!strcmp(name, "int_0x81")) expect_signal(name, case_int_0x81, SIGSEGV, SI_KERNEL_CODE, at_int_0x81, 0);
    if (!strcmp(name, "int1")) expect_signal(name, case_int1, SIGTRAP, -1, at_int1 + 1, -1);
    // A 64-bit process's int $0x80 is a call of the IA-32 table, as Linux's IA32_EMULATION has it
    // (refactor/57-ia32.md): getpid. A host kernel built without it answers -ENOSYS, so natively only
    // that the process survives.
    if (!strcmp(name, "int_0x80")) {
        if (host) expect_survival(name, case_int_0x80);
        else expect_result(name, case_int_0x80, (long)getpid());
    }
    if (!strcmp(name, "sysenter")) {
        if (host) expect_survival(name, case_sysenter);
        else expect_signal(name, case_sysenter, SIGSEGV, SI_KERNEL_CODE, at_sysenter, 0);
    }
    if (!strcmp(name, "sysret")) expect_signal(name, case_sysret, SIGSEGV, SI_KERNEL_CODE, at_sysret, 0);
}

static void test_far(const char *name) {
    if (!strcmp(name, "far_jmp")) expect_result(name, case_far_jmp, 1);
    if (!strcmp(name, "far_call")) expect_result(name, case_far_call, 2);
    if (!strcmp(name, "far_jmp_data"))
        expect_signal(name, case_far_jmp_data, SIGSEGV, SI_KERNEL_CODE, at_far_jmp_data, 0);
    if (!strcmp(name, "far_jmp_compat")) expect_result(name, case_far_jmp_compat, 6);
    if (!strcmp(name, "retf")) expect_result(name, case_retf, 3);
    if (!strcmp(name, "iretq")) expect_result(name, case_iretq, 4);
    if (!strcmp(name, "iretq_bad")) expect_signal(name, case_iretq_bad, SIGSEGV, SI_KERNEL_CODE, at_iretq_bad, 0);
}

static void test_segments(const char *name) {
    if (!strcmp(name, "mov_gs")) expect_result(name, case_mov_gs, getpid());
    if (!strcmp(name, "gs_store")) expect_signal(name, case_gs_store, SIGSEGV, SEGV_MAPERR_CODE, at_gs_store, 0x28);
    if (!strcmp(name, "mov_fs")) expect_result(name, case_mov_fs, 0);
    // Linux runs them where it enabled FSGSBASE for user space, which AT_HWCAP2 says.
    int fsgsbase = (getauxval(AT_HWCAP2) & 2) != 0;
    if (!strcmp(name, "rdfsbase")) {
        uintptr_t fs;
        __asm__("mov %%fs:0, %0" : "=r"(fs));
        if (fsgsbase) expect_result(name, case_rdfsbase, (long)fs);
        else expect_signal(name, case_rdfsbase, SIGILL, ILL_ILLOPN_CODE, at_rdfsbase, (long)(uintptr_t)at_rdfsbase);
    }
    if (!strcmp(name, "wrgsbase")) {
        if (fsgsbase) expect_result(name, case_wrgsbase, 0);
        else expect_signal(name, case_wrgsbase, SIGILL, ILL_ILLOPN_CODE, at_wrgsbase, (long)(uintptr_t)at_wrgsbase);
    }
}

static long pkru;
static long wrpkru_saved(void) { return case_wrpkru(pkru ^ 0xc); }

// XRSTOR of an area whose XMM0 and (with PKU) PKRU differ from the registers: both load.
static void test_xrstor(const char *name) {
    unsigned a, b, c, d;
    __cpuid(1, a, b, c, d);
    if (!(c >> 27 & 1)) return; // no OSXSAVE
    uint32_t low, high;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    uint64_t mask = ((uint64_t)high << 32 | low) & ~(UINT64_C(3) << 17); // not AMX's, which ask first
    unsigned char *area = aligned_alloc(64, 16384);
    memset(area, 0, 16384);
    __asm__ volatile("xsave64 (%0)" : : "r"(area), "a"((uint32_t)mask), "d"((uint32_t)(mask >> 32)) : "memory");
    static const unsigned char pattern[16] = "xrstor's xmm0!!";
    memcpy(area + 160, pattern, 16);
    area[512] |= 2; // XSTATE_BV: SSE
    int pku = has_ospke() && (mask >> 9 & 1);
    uint32_t before = 0, want = 0;
    if (pku) {
        __cpuid_count(0xd, 9, a, b, c, d);
        before = (uint32_t)case_rdpkru();
        want = before ^ 0xc; // key 1's bits: nothing uses key 1
        memcpy(area + b, &want, 4);
        area[513] |= 2; // XSTATE_BV: PKRU
    }
    unsigned char xmm0[16];
    __asm__ volatile("xrstor64 (%1)\n\tmovdqu %%xmm0, %0"
                     : "=m"(xmm0)
                     : "r"(area), "a"((uint32_t)mask), "d"((uint32_t)(mask >> 32))
                     : "memory", "xmm0");
    if (memcmp(xmm0, pattern, 16)) fail(name, "XMM0 not loaded");
    if (pku) {
        uint32_t after = (uint32_t)case_rdpkru();
        case_wrpkru(before);
        if (after != want) fail(name, "PKRU %#x, expected %#x", after, want);
    }
    free(area);
}

static void test_pkru(const char *name) {
    if (!has_ospke()) {
        if (!strcmp(name, "rdpkru"))
            expect_signal(name, case_rdpkru, SIGILL, ILL_ILLOPN_CODE, at_rdpkru, (long)(uintptr_t)at_rdpkru);
        return;
    }
    if (!strcmp(name, "rdpkru")) {
        pkru = case_rdpkru();
        expect_result(name, wrpkru_saved, pkru ^ 0xc);
        long now = case_rdpkru();
        case_wrpkru(pkru);
        if (now != (pkru ^ 0xc)) fail(name, "PKRU %#lx after WRPKRU, expected %#lx", now, pkru ^ 0xc);
    }
    if (!strcmp(name, "wrpkru_bad")) expect_signal(name, case_wrpkru_bad, SIGSEGV, SI_KERNEL_CODE, at_wrpkru_bad, 0);
}

// Code translated after a fork is each process's own (the engine's code memory, which a fork does
// not copy as it copies private memory, host/linux/shadow_x86_64.c): the child translates a function, then the
// parent another one, where the child's went in its own code memory; each then runs its own.
__attribute__((noinline)) static long parent_code(long x) { return x * 3 + 1; }
__attribute__((noinline)) static long child_code(long x) { return x * 5 + 2; }

static void test_fork_code(const char *name) {
    int to_parent[2], to_child[2];
    char byte = 0;
    long (*volatile parent_fn)(long) = parent_code, (*volatile child_fn)(long) = child_code;
    if (pipe(to_parent) || pipe(to_child)) {
        fail(name, "pipe");
        return;
    }
    fflush(stdout);
    pid_t child = fork();
    if (child < 0) {
        fail(name, "fork");
        return;
    }
    if (!child) {
        alarm(20); // code the parent changed may never return
        long first = child_fn(7);
        if (write(to_parent[1], &byte, 1) != 1 || read(to_child[0], &byte, 1) != 1) _exit(2);
        long again = 0;
        for (int i = 0; i < 1000; ++i) again += child_fn(7);
        _exit(first == 37 && again == 37000 ? 0 : 1);
    }
    long result = 0;
    alarm(20);
    if (read(to_parent[0], &byte, 1) == 1) {
        result = parent_fn(7);
        for (int i = 0; i < 1000; ++i) result += parent_fn(7) - 22;
    }
    int ok = write(to_child[1], &byte, 1) == 1;
    int status = 0;
    waitpid(child, &status, 0);
    alarm(0);
    if (!ok || result != 22) fail(name, "the parent's function gave %ld, expected 22", result);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) fail(name, "the child's function failed (status %#x)", status);
    close(to_parent[0]);
    close(to_parent[1]);
    close(to_child[0]);
    close(to_child[1]);
}

// Where Linux's user address space ends on this machine (TASK_SIZE_MAX): 2^47 less a page with
// four levels of page tables, 2^56 less a page with five (LA57), where Linux takes an FS or GS base
// up to there. Learned from the kernel that runs the program: under vmia the guest's (four levels,
// GuestAbi.task_size) whatever the host has, natively the host's. The page below 2^56 less a page
// can be mapped only with five levels (tests/linux/smoke.c, user_space_end).
static uint64_t user_space_end(void) {
    const uint64_t five_levels = (UINT64_C(1) << 56) - 4096;
    void *last = (void *)(uintptr_t)(five_levels - 4096);
    void *at = mmap(last, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (at != MAP_FAILED) munmap(at, 4096); // a kernel without MAP_FIXED_NOREPLACE takes it as a hint
    return at == last ? five_levels : (UINT64_C(1) << 47) - 4096;
}

// arch_prctl(ARCH_SET_GS) gives gs: operands the base it sets (64-bit Wine keeps its TEB there),
// ARCH_GET_GS reads it back, a fork child keeps it, a base at TASK_SIZE_MAX is EPERM and one a page
// below is taken, and MOV to GS (mov_gs) loads base 0 again.
static long read_gs_8(void) {
    long value;
    __asm__ volatile("mov %%gs:8, %0" : "=r"(value));
    return value;
}

// gs:[eax] and gs:[eax + ecx * 4 + disp8]: an address-size prefix (67) cuts the offset to 32 bits,
// and the segment's base is then added whole. ART's Thread::InitCpu checks its thread pointer so
// (mov r14, gs:[eax]) after ARCH_SET_GS, with the base far above 4 GiB.
static long read_gs_eax(unsigned offset) {
    long value;
    __asm__ volatile(".byte 0x65, 0x67, 0x48, 0x8b, 0x00" : "=a"(value) : "a"(offset)); // mov rax, gs:[eax]
    return value;
}
static long read_gs_eax_ecx4(unsigned offset, unsigned index) {
    long value;
    // mov rdx, gs:[eax + ecx * 4 + 8]
    __asm__ volatile(".byte 0x65, 0x67, 0x48, 0x8b, 0x54, 0x88, 0x08" : "=d"(value) : "a"(offset), "c"(index));
    return value;
}

static void test_arch_gs(const char *name) {
    enum { SET_GS = 0x1001, GET_GS = 0x1004 };
    static long block[2] = {0, 0x5a5a1234};
    unsigned long base = 0;
    if (syscall(158, SET_GS, (unsigned long)block)) {
        fail(name, "ARCH_SET_GS failed");
        return;
    }
    long value = read_gs_8();
    if (syscall(158, GET_GS, &base) || base != (unsigned long)block)
        fail(name, "ARCH_GET_GS gave %#lx, expected %p", base, (void *)block);
    if (value != 0x5a5a1234) fail(name, "gs:8 read %#lx, expected 0x5a5a1234", value);
    // A base above 4 GiB (mmap's, natively and in the arena), where cutting it to 32 bits shows.
    long *high = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (high == MAP_FAILED || (unsigned long)high >> 32 == 0) {
        fail(name, "no page above 4 GiB for gs:[eax]");
    } else {
        high[1] = 0x5a5a5678;
        if (syscall(158, SET_GS, (unsigned long)high)) fail(name, "ARCH_SET_GS to %p failed", (void *)high);
        if ((value = read_gs_eax(8)) != 0x5a5a5678) fail(name, "gs:[eax] read %#lx, expected 0x5a5a5678", value);
        // eax + ecx * 4 + 8 wraps to 8 in 32 bits: 0xfffffffc + 1 * 4 + 8.
        if ((value = read_gs_eax_ecx4(0xfffffffcu, 1)) != 0x5a5a5678)
            fail(name, "gs:[eax + ecx * 4 + 8] read %#lx, expected 0x5a5a5678", value);
        syscall(158, SET_GS, (unsigned long)block);
        munmap(high, 4096);
    }
    pid_t child = fork();
    if (!child) _exit(read_gs_8() == 0x5a5a1234 ? 0 : 1);
    int status = 0;
    waitpid(child, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status)) fail(name, "the fork child lost the GS base (status %#x)", status);
    uint64_t end = user_space_end();
    if (syscall(158, SET_GS, end) != -1) fail(name, "a base at TASK_SIZE_MAX (%#lx) was taken", (unsigned long)end);
    if (syscall(158, SET_GS, end - 4096)) fail(name, "a base a page below TASK_SIZE_MAX (%#lx) was refused", (unsigned long)end);
    if (case_mov_gs() != getpid()) fail(name, "mov to gs did not answer as mov_gs");
    base = 1;
    if (syscall(158, GET_GS, &base) || base) fail(name, "mov to gs left base %#lx, expected 0", base);
}

// A fault_* case: SIGSEGV at the instruction, with every register as fault_regs set it.
static void test_fault_registers(const char *name, long (*fn)(void), const void *rip, long address) {
    expect_signal(name, fn, SIGSEGV, SEGV_MAPERR_CODE, rip, address);
    static const int order[16] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
                                  REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
    for (int i = 0; i < 16; ++i) {
        long expected = i == 0 ? 0x40 : i == 4 ? fault_rsp : 0x5100 + i;
        if (caught.gregs[order[i]] != expected)
            fail(name, "register %d is %#lx, expected %#lx", i, (long)caught.gregs[order[i]], expected);
    }
}

// The processor's exception in the signal's sigcontext (trapno, err), as Linux gives it: Wine tells
// page faults from other faults, and writes from reads, by them.
static void expect_trap(const char *name, long (*fn)(void), int signal, long trapno, long error) {
    long result;
    if (!run(fn, &result) || caught.signal != signal) {
        fail(name, "no signal %d", signal);
        return;
    }
    if (caught.gregs[REG_TRAPNO] != trapno || (error >= 0 && caught.gregs[REG_ERR] != error))
        fail(name, "trapno %ld err %#lx, expected trapno %ld err %#lx", (long)caught.gregs[REG_TRAPNO],
             (long)caught.gregs[REG_ERR], trapno, error);
}

static void test_trap_context(const char *name) {
    expect_trap(name, case_read_fault, SIGSEGV, 14, 4);  // #PF: user, read, not present
    expect_trap(name, case_fault_gs, SIGSEGV, 14, 6);    // #PF: user, write (a rewritten gs: store)
    expect_trap(name, case_fault_call, SIGSEGV, 14, 4);  // #PF: the target of call [mem]
    expect_trap(name, case_ud2, SIGILL, 6, -1);          // #UD
    expect_trap(name, case_int3, SIGTRAP, 3, -1);        // #BP
    expect_trap(name, case_sysret, SIGSEGV, 13, 0);      // #GP
}

static const char *const names[] = {
    "int3", "int_3", "int_4", "int_0x81", "int1", "int_0x80", "sysenter", "sysret", "far_jmp", "far_call",
    "far_jmp_data", "far_jmp_compat", "retf", "iretq", "iretq_bad", "mov_gs", "gs_store", "mov_fs", "rdfsbase",
    "wrgsbase", "rdpkru", "wrpkru_bad", "xrstor", "fork_code", "arch_gs", "fault_gs", "fault_call", "fault_jmp", "trap_context",
};

static void test(const char *name) {
    test_int(name);
    test_far(name);
    test_segments(name);
    test_pkru(name);
    if (!strcmp(name, "xrstor")) test_xrstor(name);
    if (!strcmp(name, "fork_code")) test_fork_code(name);
    if (!strcmp(name, "arch_gs")) test_arch_gs(name);
    if (!strcmp(name, "fault_gs")) test_fault_registers(name, case_fault_gs, at_fault_gs, 0x28);
    if (!strcmp(name, "fault_call")) test_fault_registers(name, case_fault_call, at_fault_call, 0x48);
    if (!strcmp(name, "trap_context")) test_trap_context(name);
    if (!strcmp(name, "fault_jmp")) test_fault_registers(name, case_fault_jmp, at_fault_jmp, 0x40 + 16 + 2 * 0x5101);
}

int main(int argc, char **argv) {
    host = getenv("ESCAPE_HOST") != NULL;
    void *low = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    if (low == MAP_FAILED) return 1;
    escape_low_stack = (unsigned long)low + 65536 - 64;
    static char alternate[65536];
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof(alternate)};
    sigaltstack(&stack, NULL);
    struct sigaction action = {.sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    sigemptyset(&action.sa_mask);
    const int signals[] = {SIGSEGV, SIGILL, SIGTRAP, SIGBUS, SIGFPE};
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i) sigaction(signals[i], &action, NULL);
    if (argc > 1 && !strcmp(argv[1], "list")) {
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) printf("%s\n", names[i]);
        return 0;
    }
    if (argc > 1) {
        for (int i = 1; i < argc; ++i) test(argv[i]);
    } else {
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) test(names[i]);
    }
    if (failures) return 1;
    printf("PASSED\n");
    return 0;
}
