#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int parent_tid;
static _Atomic int child_tid;
static atomic_int rendezvous;
static atomic_int observed_child_tid;
static atomic_int allow_exit;

#if defined(__aarch64__)
// musl's public clone() wrapper rejects CLONE_THREAD. Enter Linux clone
// directly on AArch64 so this fixture tests the kernel ABI with both libcs.
extern long clone_thread(int (*function)(void *), void *sp, unsigned long flags, void *argument,
                         int *ptid, void *tls, _Atomic int *ctid);
__asm__(".pushsection .text\n"
        ".p2align 2\n"
        ".global clone_thread\n"
        ".type clone_thread,%function\n"
        "clone_thread:\n"
        "and x1, x1, #-16\n"
        "stp x0, x3, [x1, #-16]!\n"
        "mov x0, x2\n"
        "mov x2, x4\n"
        "mov x3, x5\n"
        "mov x4, x6\n"
        "mov x8, #220\n"
        "svc #0\n"
        "cbnz x0, 1f\n"
        "mov x29, xzr\n"
        "ldp x9, x0, [sp], #16\n"
        "blr x9\n"
        "mov x8, #93\n"
        "svc #0\n"
        "brk #0\n"
        "1: ret\n"
        ".size clone_thread, . - clone_thread\n"
        ".popsection\n");
#else
static long clone_thread(int (*function)(void *), void *sp, unsigned long flags, void *argument,
                         int *ptid, void *tls, _Atomic int *ctid) {
    int tid = clone(function, sp, (int)flags, argument, ptid, tls, ctid);
    return tid < 0 ? -errno : tid;
}
#endif

static int child(void *unused) {
    (void)unused;
    // This raw Linux thread shares its creator's libc TLS. Only access atomics here.
    atomic_store(&observed_child_tid, atomic_load(&child_tid));
    while (!atomic_load(&allow_exit)) atomic_signal_fence(memory_order_seq_cst);
    return 0; // The clone wrapper performs raw SYS_exit for this thread.
}

static void *release_child(void *unused) {
    (void)unused;
    // Confirm the parent is queued on child_tid before letting the raw thread exit.
    long moved;
    do {
        moved = syscall(SYS_futex, &rendezvous, FUTEX_CMP_REQUEUE, 0, 1, &child_tid, 0);
        if (!moved) sched_yield();
    } while (!moved);
    if (moved != 1) {
        perror("requeue waiter onto child TID");
        _exit(1);
    }
    atomic_store(&allow_exit, 1);
    return NULL;
}

int main(void) {
    size_t stack_size = 1 << 20;
    char *stack = mmap(NULL, stack_size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == MAP_FAILED) { perror("mmap stack"); return 1; }
    int flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
                CLONE_PARENT_SETTID | CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID;
    int tid = clone_thread(child, stack + stack_size, flags, NULL, &parent_tid, NULL, &child_tid);
    if (tid < 0) { errno = -tid; perror("clone"); return 1; }
    while (!atomic_load(&observed_child_tid)) sched_yield();
    int observed = atomic_load(&child_tid);
    if (parent_tid != tid || atomic_load(&observed_child_tid) != tid || observed != tid) {
        fprintf(stderr, "incorrect clone TID: result=%d parent=%d child=%d\n", tid, parent_tid, observed);
        return 1;
    }

    pthread_t releaser;
    if (pthread_create(&releaser, NULL, release_child, NULL)) return 1;
    const struct timespec timeout = { .tv_sec = 2 };
    long waited = syscall(SYS_futex, &rendezvous, FUTEX_WAIT, 0, &timeout, NULL, 0);
    int error = waited < 0 ? errno : 0;
    int cleared_tid = atomic_load(&child_tid);
    if (waited != 0 || cleared_tid != 0) {
        fprintf(stderr, "wait for clear_child_tid: result=%ld errno=%d TID word=%d\n",
                waited, error, cleared_tid);
        return 1;
    }
    if (pthread_join(releaser, NULL) || munmap(stack, stack_size)) return 1;
    puts("clone set and clear TID OK");
    return 0;
}
