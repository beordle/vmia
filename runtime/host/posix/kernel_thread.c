#include "host/posix/kernel_thread.h"
#include "host/posix/errno_map.h"

#include <pthread.h>
#include <signal.h>

// The creator's frame holds the start until the new thread has taken it: no heap block that a
// fork in between would leave in the child with no thread to free it. (Darwin has no unnamed
// semaphores: a mutex and a condition.)
typedef struct {
    void (*run)(void *argument);
    void *argument;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int taken;
} Start;

static void *thread_main(void *start) {
    Start *given = start;
    void (*run)(void *) = given->run;
    void *argument = given->argument;
    pthread_mutex_lock(&given->lock);
    given->taken = 1;
    pthread_cond_signal(&given->changed);
    pthread_mutex_unlock(&given->lock); // the creator's frame goes from here on
    run(argument);
    return NULL;
}

// A host thread of the kernel layer's own (the timer thread, core/task/timer.c) gets a stack whose
// size is the worker's choice, not the C library's default: glibc's is RLIMIT_STACK (8 MiB here),
// musl's 128 KiB, Darwin's 512 KiB. It is the size the Linux worker has always run them with; it
// is address space, committed only as the thread touches it. (Guest threads' host threads are the
// workers' own, with their own sizes: HOST_THREAD_STACK_BYTES in worker/linux_x86_64.c.)
enum { KERNEL_THREAD_STACK_BYTES = 8 << 20 };

int posix_kernel_thread_start(void (*run)(void *argument), void *argument) {
    Start start = {.run = run, .argument = argument};
    pthread_mutex_init(&start.lock, NULL);
    pthread_cond_init(&start.changed, NULL);
    // The new thread starts with the creator's mask: every signal blocked from its first instruction.
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attributes, KERNEL_THREAD_STACK_BYTES);
    pthread_t thread;
    int error = pthread_create(&thread, &attributes, thread_main, &start);
    pthread_attr_destroy(&attributes);
    if (!error) {
        pthread_mutex_lock(&start.lock);
        while (!start.taken) pthread_cond_wait(&start.changed, &start.lock);
        pthread_mutex_unlock(&start.lock);
    }
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    pthread_cond_destroy(&start.changed);
    pthread_mutex_destroy(&start.lock);
    return error ? -LINUX_EAGAIN : 0;
}
