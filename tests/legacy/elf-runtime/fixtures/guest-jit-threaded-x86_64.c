#define _GNU_SOURCE
#include <cpuid.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

enum { rounds = 200, page_size = 4096 };
static atomic_uint published, acknowledged;
static unsigned char *executable;
static unsigned stale;

static void *execute_versions(void *unused) {
    (void)unused;
    int (*code)(void) = (void *)executable;
    for (unsigned generation = 1; generation <= rounds; generation++) {
        while (atomic_load_explicit(&published, memory_order_acquire) < generation)
            sched_yield();
        unsigned a, b, c, d;
        __cpuid(0, a, b, c, d);
        if ((unsigned)code() != generation) ++stale;
        atomic_store_explicit(&acknowledged, generation, memory_order_release);
    }
    return NULL;
}

int main(void) {
    int fd = (int)syscall(SYS_memfd_create, "guest-jit-shared", 0u);
    if (fd < 0 || ftruncate(fd, page_size)) return 75;
    unsigned char *writable = mmap(NULL, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    executable = mmap(NULL, page_size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
    if (writable == MAP_FAILED || executable == MAP_FAILED || writable == executable) return 75;
    close(fd);
    const unsigned char function[] = {0xb8, 0, 0, 0, 0, 0xc3};
    memcpy(writable, function, sizeof(function));
    pthread_t consumer;
    if (pthread_create(&consumer, NULL, execute_versions, NULL)) return 76;
    for (unsigned generation = 1; generation <= rounds; generation++) {
        memcpy(writable + 1, &generation, sizeof(generation));
        atomic_store_explicit(&published, generation, memory_order_release);
        while (atomic_load_explicit(&acknowledged, memory_order_acquire) < generation)
            sched_yield();
    }
    if (pthread_join(consumer, NULL)) return 76;
    printf("stale code executions: %u/%u\n", stale, rounds);
    return stale ? 77 : 0;
}
