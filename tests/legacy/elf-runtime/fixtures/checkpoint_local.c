#define _GNU_SOURCE
#include "checkpoint_abi.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct Node {
    struct Node *next;
    uint64_t value;
} Node;

static _Thread_local volatile uint64_t tls_value;

/* Require the very first instruction at the expected resume PC to execute,
 * then check the condition flags, syscall result, SIMD and PC marker. */
static long checkpoint(Node *heap) {
    const uint64_t simd = UINT64_C(0xcafe123456789abc);
#if defined(__aarch64__)
    register long status __asm__("x0");
    register long number __asm__("x8") = VMIA_LINUX_CHECKPOINT_SYSCALL;
    __asm__ volatile(
        "mov x19, %[heap]\n\t"
        "adr x20, 1f\n\t"
        "mov x22, xzr\n\t"
        "fmov d0, %[simd]\n\t"
        "cmp x19, x19\n\t"
        "svc #0\n"
        "1: mov x22, #0x5a\n\t"
        "b.ne 2f\n\t"
        "cbnz x0, 3f\n\t"
        "cmp x22, #0x5a\n\t"
        "b.ne 2f\n\t"
        "adr x21, 1b\n\t"
        "cmp x20, x21\n\t"
        "b.ne 2f\n\t"
        "cmp x19, %[heap]\n\t"
        "b.ne 2f\n\t"
        "fmov x21, d0\n\t"
        "cmp x21, %[simd]\n\t"
        "b.eq 3f\n"
        "2: mov x0, #1\n"
        "3:"
        : "=&r"(status)
        : "r"(number), [heap] "r"(heap), [simd] "r"(simd)
        : "x19", "x20", "x21", "x22", "v0", "cc", "memory");
#elif defined(__x86_64__)
    long status = VMIA_LINUX_CHECKPOINT_SYSCALL;
    __asm__ volatile(
        "mov %[heap], %%r12\n\t"
        "lea 1f(%%rip), %%r13\n\t"
        "mov $0, %%r15d\n\t"
        "movq %[simd], %%xmm0\n\t"
#if defined(__AVX__)
        "vinsertf128 $1, %%xmm0, %%ymm0, %%ymm0\n\t"
#endif
        "cmp %%r12, %%r12\n\t"
        "syscall\n"
        "1: mov $0x5a, %%r15d\n\t"
        "jne 2f\n\t"
        "test %%rax, %%rax\n\t"
        "jne 3f\n\t"
        "cmp $0x5a, %%r15d\n\t"
        "jne 2f\n\t"
        "lea 1b(%%rip), %%r14\n\t"
        "cmp %%r14, %%r13\n\t"
        "jne 2f\n\t"
        "cmp %[heap], %%r12\n\t"
        "jne 2f\n\t"
        "movq %%xmm0, %%r14\n\t"
        "cmp %[simd], %%r14\n\t"
#if defined(__AVX__)
        "jne 2f\n\t"
        "vextractf128 $1, %%ymm0, %%xmm0\n\t"
        "movq %%xmm0, %%r14\n\t"
        "cmp %[simd], %%r14\n\t"
#endif
        "je 3f\n"
        "2: mov $1, %%eax\n"
        "3:"
        : "+&a"(status)
        : [heap] "r"(heap), [simd] "r"(simd)
        : "r12", "r13", "r14", "r15", "rcx", "r11", "xmm0", "cc", "memory");
#endif
    return status;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    if (!strcmp(argv[1], "skip")) return 0;
    Node *head = malloc(sizeof(*head)), *tail = malloc(sizeof(*tail));
    assert(head && tail);
    *head = (Node){tail, 11};
    *tail = (Node){head, 31};
    volatile uint64_t stack_value = UINT64_C(0xfeedbeef);
    tls_value = UINT64_C(0x1234abcd);
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    unsigned char *guard = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(guard != MAP_FAILED);
    guard[0] = 17;
    guard[page] = 83;
    guard[2 * page] = 41;
    assert(mprotect(guard + page, page, PROT_NONE) == 0);
    if (!strcmp(argv[1], "shared"))
        assert(mmap(NULL, page, PROT_READ, MAP_SHARED | MAP_ANONYMOUS, -1, 0) != MAP_FAILED);
    if (!strcmp(argv[1], "extra-fd")) assert(open("/dev/null", O_RDONLY) == 3);

    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGUSR1);
    sigaddset(&signals, SIGUSR2);
    assert(sigprocmask(SIG_BLOCK, &signals, NULL) == 0);
    assert(chdir("/") == 0);
    umask(027);
    printf("before pid=%ld heap=%p\n", (long)getpid(), (void *)head);
    assert(fflush(stdout) == 0);

    long result = checkpoint(head);
    if (!strcmp(argv[1], "unarmed")) return result == -ENOSYS ? 0 : 2;
    assert(result == 0);
    assert(!strcmp(argv[1], "resume"));
    assert(head->next == tail && head->next->next == head);
    assert(head->value + head->next->value == 42);
    head->next->value += 7;
    assert(tail->value == 38);
    assert(tls_value == UINT64_C(0x1234abcd) && stack_value == UINT64_C(0xfeedbeef));
    assert(write(STDOUT_FILENO, guard + page, 1) == -1 && errno == EFAULT);
    assert(mprotect(guard + page, page, PROT_READ | PROT_EXEC) == 0 && guard[page] == 83);
    assert(mmap(guard + page, page, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS,
                -1, 0) == guard + page);
    assert(!guard[page] && guard[0] == 17 && guard[2 * page] == 41);
    assert(sigprocmask(SIG_BLOCK, NULL, &signals) == 0);
    assert(sigismember(&signals, SIGUSR1) == 1 && sigismember(&signals, SIGUSR2) == 1);
    char cwd[16];
    assert(getcwd(cwd, sizeof(cwd)) && !strcmp(cwd, "/"));
    assert(umask(0) == 027);
    free(tail);
    printf("after pid=%ld heap=%p value=42\n", (long)getpid(), (void *)head);
    free(head);
    return 0;
}
