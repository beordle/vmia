#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern int vmia_clone_raw(int (*function)(void *), void *stack, int flags, void *argument);
#if defined(__aarch64__)
__asm__(".global vmia_clone_raw\n"
        "vmia_clone_raw:\n"
        "and x1, x1, #-16\n"
        "stp x0, x3, [x1, #-16]!\n"
        "mov x0, x2\n"
        "mov x8, #220\n"
        "svc #0\n"
        "cbz x0, 1f\n"
        "ret\n"
        "1: mov x29, xzr\n"
        "ldp x1, x0, [sp], #16\n"
        "blr x1\n"
        "mov x8, #93\n"
        "svc #0\n");
#elif defined(__x86_64__)
__asm__(".global vmia_clone_raw\n"
        "vmia_clone_raw:\n"
        "andq $-16, %rsi\n"
        "subq $16, %rsi\n"
        "movq %rdi, (%rsi)\n"
        "movq %rcx, 8(%rsi)\n"
        "movq %rdx, %rdi\n"
        "movq $56, %rax\n"
        "syscall\n"
        "testq %rax, %rax\n"
        "jz 1f\n"
        "ret\n"
        "1: xorq %rbp, %rbp\n"
        "movq 8(%rsp), %rdi\n"
        "call *(%rsp)\n"
        "movq %rax, %rdi\n"
        "movq $60, %rax\n"
        "syscall\n");
#else
#error unsupported architecture
#endif

static _Atomic int done;
static int descriptor;
static const char *self;

// mmap of a descriptor this task opened: the table it looks in is the task's (Linux's
// files_struct), not the one the process's first thread has.
static int map_own_descriptor(void) {
    int fd = open(self, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    void *mapped = mmap(NULL, 4, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) return -1;
    int elf = !memcmp(mapped, "\177ELF", 4);
    munmap(mapped, 4);
    return elf ? 0 : -1;
}

static int child_main(void *argument) {
    (void)argument;
    int result = close(descriptor);
    if (chdir("/dev")) result = -1;
    if (map_own_descriptor()) result = -1;
    // As Android's debuggerd does from its pseudothread: a pipe, and a fork without CLONE_FILES
    // whose child execs a program that maps the files it opens and answers on the pipe. The pipe
    // is this thread's alone: the child's end keeps it open after this thread closes its own.
    int answer[2];
    if (pipe2(answer, O_CLOEXEC)) result = -1;
    pid_t child = fork();
    if (child == 0) {
        dup2(answer[1], STDOUT_FILENO);
        execl(self, self, "map", (char *)NULL);
        _exit(127);
    }
    close(answer[1]);
    char reply = 0;
    if (read(answer[0], &reply, 1) != 1 || reply != 'm') result = -1;
    close(answer[0]);
    int status = 0;
    if (child < 0 || waitpid(child, &status, __WALL) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        result = -1;
    atomic_store_explicit(&done, result ? -1 : 1, memory_order_release);
    return 0;
}

int main(int argc, char **argv) {
    self = argv[0];
    if (argc > 1 && !strcmp(argv[1], "map")) {
        if (map_own_descriptor()) return 5;
        return write(STDOUT_FILENO, "m", 1) == 1 ? 0 : 6;
    }
    char original[1024], afterward[1024] = {0};
    if (!getcwd(original, sizeof(original))) return 1;
    descriptor = open("/dev/null", O_RDONLY);
    if (descriptor < 0) return 1;
    void *stack = aligned_alloc(16, 65536);
    if (!stack) return 2;
    int flags = CLONE_VM | CLONE_SIGHAND | CLONE_THREAD;
    int child = vmia_clone_raw(child_main, (char *)stack + 65536, flags, NULL);
    if (child < 0) {
        fprintf(stderr, "clone returned %d\n", child);
        return 3;
    }
    for (int i = 0; i < 500 && !atomic_load_explicit(&done, memory_order_acquire); ++i) {
        struct timespec pause = {.tv_nsec = 1000000};
        nanosleep(&pause, NULL);
    }
    int observed = atomic_load(&done);
    int fd_status = fcntl(descriptor, F_GETFD);
    if (observed != 1 || fd_status < 0 || !getcwd(afterward, sizeof(afterward)) ||
        strcmp(original, afterward)) {
        fprintf(stderr, "clone child=%d done=%d fd=%d cwd=%s\n", child, observed, fd_status,
                afterward);
        return 4;
    }
    close(descriptor);
    puts("thread clone private files passed");
    return 0;
}
