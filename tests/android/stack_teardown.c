// A thread that unmaps its own stack, then exits, as bionic's pthread_exit does
// (__exit_with_stack_teardown): from the munmap on, nothing touches the stack, and Linux returns
// from it without touching the stack either. The exit's status comes from a register, not musl's
// `xor rdi, rdi`, so no pattern of one libc's code can answer for it. x86-64 only.
#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/futex.h>

enum { STACK = 1 << 20, THREADS = 32 };
static void *stack;
static volatile int tid_word;

__attribute__((used, noreturn)) void teardown_entry(void) {
    sigset_t all;
    sigfillset(&all);
    syscall(SYS_rt_sigprocmask, SIG_BLOCK, &all, NULL, 8);
    __asm__ volatile("mov %0, %%rdi\n mov %1, %%rsi\n xor %%edx, %%edx\n mov $11, %%eax\n syscall\n"
                     "mov %%rdx, %%rdi\n mov $60, %%eax\n syscall\n hlt\n"
                     :: "r"(stack), "r"((long)STACK) : "rax", "rdi", "rsi", "rdx", "rcx", "r11", "memory");
    __builtin_unreachable();
}

// clone(2) without a libc: the child has no stack frame of the parent's to go back to.
static long raw_clone(unsigned long flags, void *stack_top, volatile int *ptid, volatile int *ctid) {
    long ret;
    register long r10 __asm__("r10") = (long)ctid;
    register long r8 __asm__("r8") = 0;
    __asm__ volatile("syscall\n test %%rax, %%rax\n jnz 1f\n xor %%ebp, %%ebp\n call teardown_entry\n 1:"
                     : "=a"(ret)
                     : "a"(SYS_clone), "D"(flags), "S"(stack_top), "d"(ptid), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    return ret;
}

int main(void) {
    for (int i = 0; i < THREADS; ++i) {
        stack = mmap(NULL, STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (stack == MAP_FAILED) { perror("mmap"); return 1; }
        tid_word = 1;
        unsigned long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM |
                              CLONE_CHILD_CLEARTID | CLONE_PARENT_SETTID;
        long tid = raw_clone(flags, (char *)stack + STACK, &tid_word, &tid_word);
        if (tid < 0) { printf("FAILED clone: %ld\n", tid); return 1; }
        while (tid_word) syscall(SYS_futex, &tid_word, FUTEX_WAIT, tid_word, NULL, NULL, 0);
    }
    // The stacks are gone: a new mapping may take their place.
    printf("PASSED\n");
    return 0;
}
