#include <os/lock.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static atomic_int ready;

static void *owner(void *unused) {
    (void)unused;
    os_unfair_lock_lock(&lock);
    return NULL;
}

static void *live_owner(void *unused) {
    (void)unused;
    os_unfair_lock_lock(&lock);
    atomic_store_explicit(&ready, 1, memory_order_release);
    usleep(100000);
    os_unfair_lock_unlock(&lock);
    return NULL;
}

static void *main_owner_waiter(void *unused) {
    (void)unused;
    atomic_store_explicit(&ready, 1, memory_order_release);
    os_unfair_lock_lock(&lock);
    puts("acquired");
    os_unfair_lock_unlock(&lock);
    return NULL;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--main-owner")) {
        os_unfair_lock_lock(&lock);
        pthread_t waiter;
        if (pthread_create(&waiter, NULL, main_owner_waiter, NULL)) return 2;
        while (!atomic_load_explicit(&ready, memory_order_acquire)) sched_yield();
        puts("owner ready");
        fflush(stdout);
        usleep(100000);
        os_unfair_lock_unlock(&lock);
        return pthread_join(waiter, NULL) ? 2 : 0;
    }
    int live = argc == 2 && !strcmp(argv[1], "--live");
    pthread_t thread;
    if (pthread_create(&thread, NULL, live ? live_owner : owner, NULL)) return 2;
    if (live) {
        while (!atomic_load_explicit(&ready, memory_order_acquire)) sched_yield();
    } else if (pthread_join(thread, NULL)) {
        return 2;
    }
    puts(live ? "owner ready" : "owner exited");
    fflush(stdout);
    os_unfair_lock_lock(&lock);
    puts("acquired");
    if (live) {
        os_unfair_lock_unlock(&lock);
        if (pthread_join(thread, NULL)) return 2;
    }
    return 0;
}
