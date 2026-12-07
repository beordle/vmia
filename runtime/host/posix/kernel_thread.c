#include "host/posix/kernel_thread.h"
#include "core/errno_map.h"

#include <pthread.h>
#include <signal.h>
#include <stdlib.h>

typedef struct {
    void (*run)(void *argument);
    void *argument;
} Start;

static void *thread_main(void *start) {
    Start begun = *(Start *)start;
    free(start);
    begun.run(begun.argument);
    return NULL;
}

int posix_kernel_thread_start(void (*run)(void *argument), void *argument) {
    Start *start = malloc(sizeof(*start));
    if (!start) return -LINUX_ENOMEM;
    *start = (Start){run, argument};
    // The new thread starts with the creator's mask: every signal blocked from its first instruction.
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    pthread_t thread;
    int error = pthread_create(&thread, &attributes, thread_main, start);
    pthread_attr_destroy(&attributes);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) {
        free(start);
        return -LINUX_EAGAIN;
    }
    return 0;
}
