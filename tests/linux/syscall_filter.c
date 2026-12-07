// The Linux worker's system call filter (runtime/host/linux/syscall_filter.h) in a host process: after
// linux_syscall_filter_install, a 32-bit system call (int 0x80) or an x32 one ends the process with
// SIGSYS, on the thread that installed it and on one that was already running, while x86-64
// system calls go on. With the debugging switch no-seccomp nothing is filtered.
//
//   syscall_filter          prints PASSED
//   syscall_filter unsafe   checks that the switch no-seccomp leaves the filter out; prints PASSED

#include "host/linux/syscall_filter.h"

#include "core/util/debug_options.h"

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;

static long int80_getpid(void) {
    long result = 20; // getpid in the 32-bit table
    __asm__ volatile("int $0x80" : "+a"(result) : : "memory");
    return result;
}

static long x32_getpid(void) {
    long result = 0x40000000 | SYS_getpid;
    __asm__ volatile("syscall" : "+a"(result) : : "rcx", "r11", "memory");
    return result;
}

static volatile int go, done;

static void *waiter(void *arg) {
    (void)arg;
    while (!__atomic_load_n(&go, __ATOMIC_ACQUIRE)) sched_yield();
    int80_getpid(); // on a thread that was running when the filter came
    __atomic_store_n(&done, 1, __ATOMIC_RELEASE);
    return NULL;
}

// Runs `what` in a child with the filter installed; it must end with SIGSYS (or exit 0 when
// `sigsys` is 0).
static void expect_child(const char *name, int what, int sigsys) {
    pid_t child = fork();
    if (child == 0) {
        pthread_t thread;
        if (what == 3 && pthread_create(&thread, NULL, waiter, NULL)) _exit(3);
        if (linux_syscall_filter_install()) _exit(4);
        if (getpid() <= 0) _exit(5); // x86-64 system calls go on
        switch (what) {
        case 1: int80_getpid(); break;
        case 2: x32_getpid(); break;
        case 3:
            __atomic_store_n(&go, 1, __ATOMIC_RELEASE);
            pthread_join(thread, NULL);
            break;
        }
        _exit(0);
    }
    int status;
    if (waitpid(child, &status, 0) != child) {
        printf("%s: FAILED: waitpid\n", name);
        ++failures;
        return;
    }
    int ok = sigsys ? WIFSIGNALED(status) && WTERMSIG(status) == SIGSYS : WIFEXITED(status) && !WEXITSTATUS(status);
    if (!ok) {
        printf("%s: FAILED: status %#x\n", name, status);
        ++failures;
    } else {
        printf("ok %s\n", name);
    }
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "unsafe")) {
        const char *settings[] = {"no-seccomp"};
        const DebugOptionInfo *const tables[] = {linux_syscall_filter_debug_options, NULL};
        if (debug_options_set(settings, 1, tables)) return 2;
        expect_child("unsafe-int80", 1, 0);
    } else {
        expect_child("x86-64", 0, 0);
        expect_child("int80", 1, 1);
        expect_child("x32", 2, 1);
        expect_child("int80-other-thread", 3, 1);
    }
    printf(failures ? "FAILED\n" : "PASSED\n");
    return failures != 0;
}
