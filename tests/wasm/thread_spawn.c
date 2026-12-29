// The threads of a native wasm32 program (tests/wasm/native_wasm_thread_spawn.mjs):
//   thread_spawn nested N   a chain: each thread starts the next and sleeps until it ends
//   thread_spawn wide N     N threads that exist at once
//   thread_spawn churn N    N threads, one after another
//   thread_spawn detach N   N detached threads, one after another: the pages of their stacks are used again
//   thread_spawn beat N     N threads that write to the swap device now and then, without end
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static atomic_int ran;
static pthread_barrier_t together;

static int start(pthread_t *thread, void *(*run)(void *), intptr_t value) {
    int err = pthread_create(thread, NULL, run, (void *)value);
    if (err) fprintf(stderr, "pthread_create: %s\n", strerror(err));
    return err;
}

static void *nested(void *left) {
    ++ran;
    pthread_t next;
    if ((intptr_t)left > 1 && !start(&next, nested, (intptr_t)left - 1)) pthread_join(next, NULL);
    return NULL;
}

static void *wide(void *unused) {
    (void)unused;
    pthread_barrier_wait(&together);
    ++ran;
    return NULL;
}

static void *churn(void *unused) {
    ++ran;
    return unused;
}

static sem_t over;

static void *detached(void *unused) {
    ++ran;
    sem_post(&over);
    return unused;
}

static void *beat(void *fd) {
    while (pwrite((int)(intptr_t)fd, "beat", 4, 0) == 4) usleep(5000);
    return fd;
}

int main(int argc, char **argv) {
    int count = argc > 2 ? atoi(argv[2]) : 0;
    pthread_t threads[256];
    if (count < 1) return 2;
    if (!strcmp(argv[1], "nested")) {
        if (start(threads, nested, count)) return 1;
        pthread_join(threads[0], NULL);
    } else if (!strcmp(argv[1], "wide") && count <= 256) {
        pthread_barrier_init(&together, NULL, (unsigned)count);
        for (int i = 0; i < count; ++i)
            if (start(&threads[i], wide, 0)) return 1;
        for (int i = 0; i < count; ++i) pthread_join(threads[i], NULL);
    } else if (!strcmp(argv[1], "churn")) {
        for (int i = 0; i < count; ++i) {
            if (start(threads, churn, 0)) return 1;
            pthread_join(threads[0], NULL);
        }
    } else if (!strcmp(argv[1], "detach")) {
        size_t few = 0;
        for (int i = 0; i < count; ++i) {
            if (start(threads, detached, 0) || pthread_detach(threads[0])) return 1;
            sem_wait(&over);
            if (i == 9) few = __builtin_wasm_memory_size(0);
        }
        usleep(100000); // The last ones are past their return.
        if (__builtin_wasm_memory_size(0) > few + 32) printf("%zu pages more\n", __builtin_wasm_memory_size(0) - few);
    } else if (!strcmp(argv[1], "beat") && count <= 256) {
        int fd = open("/dev/vmia-swap", O_RDWR);
        for (int i = 0; i < count; ++i)
            if (start(&threads[i], beat, fd)) return 1;
        pthread_join(threads[0], NULL); // The main thread sleeps in a futex, as a program at work does.
        return 1;
    } else {
        return 2;
    }
    printf("ran %d\n", (int)ran);
    return ran == count ? 0 : 1;
}
