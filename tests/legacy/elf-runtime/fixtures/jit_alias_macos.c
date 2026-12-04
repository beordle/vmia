#include "jit_alias.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum {
    CHANGED_PAGE = JIT_GUEST_PAGE_SIZE,
    NEIGHBOR_PAGE = 2 * JIT_GUEST_PAGE_SIZE,
    ARM64_MOVZ_W0 = 0x52800000,
    ARM64_RET = 0xd65f03c0,
    ROUNDS = 200,
};

static size_t emit_leaf(const void *source, void *output, size_t capacity) {
    uint32_t words[2];
    if (capacity < sizeof(words)) return 0;
    memcpy(words, source, sizeof(words));
    if ((words[0] & ~UINT32_C(0x001fffe0)) != ARM64_MOVZ_W0 || words[1] != ARM64_RET) return 0;
    memcpy(output, words, sizeof(words));
    return sizeof(words);
}

static uint32_t mov_value(unsigned value) {
    return ARM64_MOVZ_W0 | (value << 5);
}

static int store_value(JitAliasCache *cache, size_t page, unsigned value) {
    int error = jit_alias_store(cache, jit_alias_views(cache).writable + page, mov_value(value));
    if (error) fprintf(stderr, "JIT store at offset %zu: %s\n", page, strerror(error));
    return !error;
}

static int expect_value(JitAliasCache *cache, size_t page, int expected) {
    int result;
    int error = jit_alias_call(cache, jit_alias_views(cache).executable + page, &result);
    if (error) {
        fprintf(stderr, "JIT call at offset %zu: %s\n", page, strerror(error));
        return 0;
    }
    if (result == expected) return 1;
    fprintf(stderr, "JIT call at offset %zu returned %d, expected %d\n", page, result, expected);
    return 0;
}

static int expect_stats(JitAliasCache *cache, size_t page, uint64_t faults, uint64_t publications) {
    JitAliasPageStats stats = jit_alias_page_stats(cache, page);
    if (stats.write_faults == faults && stats.publications == publications &&
        stats.generation == stats.published_generation) return 1;
    fprintf(stderr, "JIT page %zu: faults=%llu publications=%llu generation=%llu published=%llu\n",
            page, (unsigned long long)stats.write_faults, (unsigned long long)stats.publications,
            (unsigned long long)stats.generation, (unsigned long long)stats.published_generation);
    return 0;
}

static int alias_test(JitAliasCache *cache) {
    if (!store_value(cache, CHANGED_PAGE, 42)) return 1;
    JitAliasViews views = jit_alias_views(cache);
    uint32_t visible;
    memcpy(&visible, views.executable + CHANGED_PAGE, sizeof(visible));
    if (visible != mov_value(42)) {
        fputs("JIT write was not visible through the read alias\n", stderr);
        return 1;
    }
    if (!expect_value(cache, NEIGHBOR_PAGE, 99) || !expect_value(cache, CHANGED_PAGE, 42) ||
        !expect_value(cache, CHANGED_PAGE, 42) || !expect_stats(cache, CHANGED_PAGE, 1, 2) ||
        !expect_stats(cache, NEIGHBOR_PAGE, 0, 1)) return 1;
    int unexpected;
    if (jit_alias_call(cache, views.writable + CHANGED_PAGE, &unexpected) != EINVAL ||
        jit_alias_store(cache, views.executable + CHANGED_PAGE, 0) != EINVAL) {
        fputs("JIT accepted an operation through the wrong alias\n", stderr);
        return 1;
    }
    if (jit_alias_store(cache, views.writable + CHANGED_PAGE, 0) ||
        jit_alias_call(cache, views.executable + CHANGED_PAGE, &unexpected) != ENOEXEC) {
        fputs("JIT accepted an unsupported replacement instruction\n", stderr);
        return 1;
    }
    puts("JIT aliases: 41 -> 42, one subpage invalidated");
    return 0;
}

typedef struct {
    JitAliasCache *cache;
    atomic_uint written;
    atomic_uint executed;
    unsigned failures;
} Exchange;

static void *execute_updates(void *argument) {
    Exchange *exchange = argument;
    for (unsigned round = 1; round <= ROUNDS; ++round) {
        unsigned written;
        while ((written = atomic_load_explicit(&exchange->written, memory_order_acquire)) < round)
            sched_yield();
        if (written > ROUNDS) break;
        if (!expect_value(exchange->cache, CHANGED_PAGE, 100 + round) ||
            !expect_value(exchange->cache, NEIGHBOR_PAGE, 99)) ++exchange->failures;
        atomic_store_explicit(&exchange->executed, round, memory_order_release);
    }
    return NULL;
}

static int threaded_test(JitAliasCache *cache) {
    Exchange exchange = {.cache = cache};
    pthread_t executor;
    int error = pthread_create(&executor, NULL, execute_updates, &exchange);
    if (error) {
        fprintf(stderr, "JIT executor thread: %s\n", strerror(error));
        return 1;
    }
    int failed = 0;
    for (unsigned round = 1; round <= ROUNDS; ++round) {
        // On alternating rounds the writer publishes, and the executor must
        // call those same instructions from its own thread's executable view.
        if (!store_value(cache, CHANGED_PAGE, 100 + round) ||
            (!(round & 1) && !expect_value(cache, CHANGED_PAGE, 100 + round))) {
            failed = 1;
            atomic_store_explicit(&exchange.written, ROUNDS + 1, memory_order_release);
            break;
        }
        atomic_store_explicit(&exchange.written, round, memory_order_release);
        while (atomic_load_explicit(&exchange.executed, memory_order_acquire) < round) sched_yield();
    }
    if (pthread_join(executor, NULL)) _exit(125);
    if (failed || exchange.failures || !expect_stats(cache, CHANGED_PAGE, ROUNDS, ROUNDS + 1) ||
        !expect_stats(cache, NEIGHBOR_PAGE, 0, 1)) return 1;
    printf("JIT threads: %u updates, zero stale executions\n", ROUNDS);
    return 0;
}

static void capture_write_fault(int signal, siginfo_t *info, void *context) {
    (void)context;
    jit_alias_handle_fault(info->si_addr);
    _exit(128 + signal);
}

int jit_alias_probe(const char *mode) {
    if (strcmp(mode, "alias") && strcmp(mode, "threaded")) return 2;
    struct sigaction action = {.sa_sigaction = capture_write_fault, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, NULL) || sigaction(SIGBUS, &action, NULL)) {
        perror("JIT fault handler");
        return 125;
    }
    JitAliasCache *cache = jit_alias_create(emit_leaf);
    if (!cache) {
        perror("JIT alias cache");
        return 125;
    }
    int result = 1;
    JitAliasViews views = jit_alias_views(cache);
    if (views.writable != views.executable &&
        !jit_alias_store(cache, views.writable + CHANGED_PAGE + sizeof(uint32_t), ARM64_RET) &&
        !jit_alias_store(cache, views.writable + NEIGHBOR_PAGE + sizeof(uint32_t), ARM64_RET) &&
        store_value(cache, CHANGED_PAGE, 41) && store_value(cache, NEIGHBOR_PAGE, 99) &&
        expect_value(cache, CHANGED_PAGE, 41) && expect_value(cache, NEIGHBOR_PAGE, 99)) {
        result = !strcmp(mode, "alias") ? alias_test(cache) : threaded_test(cache);
    }
    jit_alias_destroy(cache);
    return result;
}
