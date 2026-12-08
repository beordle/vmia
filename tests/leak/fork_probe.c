// The harness's check of its own instrument (tests/leak/run.sh): host_leak_check, in the child of
// a fork() made by a second thread, finds a block that nothing points to and passes one that only
// the forking thread's stack points to. LeakSanitizer by itself misses that stack
// (runtime/host/linux/leak_check.h); a guest's fork is often such a fork. The child calls
// host_leak_forked as the worker's fork does (host/linux/process_table.c, fork_host).
//
// Exit status: 0 when both hold, 1 when the check misses the leak, 2 when it takes the block on
// the stack for one.

#include "host/linux/leak_check.h"

#include <pthread.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

static void *volatile sink; // a block put here and dropped is a leak the compiler cannot remove

// The status of a child that checks its heap: with a leak of its own, or with a block only its
// stack holds.
static int child_check(int leak) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (!pid) {
        host_leak_forked();
        void *volatile held = malloc(4321);
        if (leak) {
            sink = malloc(1234);
            sink = NULL;
        }
        int found = host_leak_check();
        free(held);
        _exit(found ? 1 : 0);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return -1;
    return WEXITSTATUS(status);
}

static void *second_thread(void *result) {
    int leak = child_check(1), held = child_check(0);
    *(int *)result = leak != 1 ? 1 : held != 0 ? 2 : 0;
    return NULL;
}

int main(void) {
    int result = 1;
    pthread_t thread;
    if (pthread_create(&thread, NULL, second_thread, &result) || pthread_join(thread, NULL)) return 1;
    return result;
}
