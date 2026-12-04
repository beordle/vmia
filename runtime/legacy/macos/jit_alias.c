#include "jit_alias.h"
#include "jit_publish.h"

#include <errno.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

struct JitAliasCache {
    pthread_mutex_t lock;
    unsigned char *write_alias;
    const unsigned char *read_alias;
    unsigned char *code;
    JitEmit emit;
    JitAliasPageStats pages[JIT_HOST_PAGE_SIZE / JIT_GUEST_PAGE_SIZE];
    int write_protected;
    int failed;
};

static _Thread_local sigjmp_buf write_fault;
static _Thread_local _Atomic(uintptr_t) expected_fault_address;
_Static_assert(ATOMIC_POINTER_LOCK_FREE == 2, "fault address must be lock-free");

void jit_alias_handle_fault(const void *address) {
    uintptr_t expected = atomic_load_explicit(&expected_fault_address, memory_order_relaxed);
    if (expected && expected == (uintptr_t)address) siglongjmp(write_fault, 1);
}

static int try_store(volatile uint32_t *target, uint32_t word) {
    if (sigsetjmp(write_fault, 1)) {
        atomic_store_explicit(&expected_fault_address, 0, memory_order_relaxed);
        return 1;
    }
    atomic_store_explicit(&expected_fault_address, (uintptr_t)target, memory_order_relaxed);
    atomic_signal_fence(memory_order_seq_cst);
    *target = word;
    atomic_signal_fence(memory_order_seq_cst);
    atomic_store_explicit(&expected_fault_address, 0, memory_order_relaxed);
    return 0;
}

JitAliasCache *jit_alias_create(JitEmit emit) {
    if (getpagesize() != JIT_HOST_PAGE_SIZE || !emit) {
        errno = EINVAL;
        return NULL;
    }
    JitAliasCache *cache = calloc(1, sizeof(*cache));
    if (!cache) return NULL;
    int error = pthread_mutex_init(&cache->lock, NULL);
    if (error) {
        free(cache);
        errno = error;
        return NULL;
    }
    cache->emit = emit;
    cache->write_alias = mmap(NULL, JIT_HOST_PAGE_SIZE, PROT_READ | PROT_WRITE,
                              MAP_ANON | MAP_SHARED, -1, 0);
    if (cache->write_alias == MAP_FAILED) goto fail;
    mach_vm_address_t alias = 0;
    vm_prot_t current, maximum;
    kern_return_t status = mach_vm_remap(mach_task_self(), &alias, JIT_HOST_PAGE_SIZE, 0, VM_FLAGS_ANYWHERE,
                                        mach_task_self(), (mach_vm_address_t)cache->write_alias,
                                        FALSE, &current, &maximum, VM_INHERIT_NONE);
    if (status != KERN_SUCCESS) {
        errno = EIO;
        goto fail;
    }
    cache->read_alias = (const void *)(uintptr_t)alias;
    if (mprotect((void *)cache->read_alias, JIT_HOST_PAGE_SIZE, PROT_READ)) goto fail;
    cache->code = mmap(NULL, JIT_HOST_PAGE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC,
                       MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
    if (cache->code == MAP_FAILED) goto fail;
    for (size_t index = 0; index < sizeof(cache->pages) / sizeof(cache->pages[0]); ++index)
        cache->pages[index].generation = 1;
    return cache;

fail:
    error = errno;
    jit_alias_destroy(cache);
    errno = error;
    return NULL;
}

void jit_alias_destroy(JitAliasCache *cache) {
    if (cache->code && cache->code != MAP_FAILED) munmap(cache->code, JIT_HOST_PAGE_SIZE);
    if (cache->read_alias) munmap((void *)cache->read_alias, JIT_HOST_PAGE_SIZE);
    if (cache->write_alias && cache->write_alias != MAP_FAILED) munmap(cache->write_alias, JIT_HOST_PAGE_SIZE);
    pthread_mutex_destroy(&cache->lock);
    free(cache);
}

JitAliasViews jit_alias_views(const JitAliasCache *cache) {
    return (JitAliasViews){cache->write_alias, cache->read_alias};
}

int jit_alias_store(JitAliasCache *cache, const void *guest_address, uint32_t word) {
    size_t offset = (uintptr_t)guest_address - (uintptr_t)cache->write_alias;
    if (offset >= JIT_HOST_PAGE_SIZE || offset % sizeof(word)) return EINVAL;
    pthread_mutex_lock(&cache->lock);
    int error = cache->failed;
    JitAliasPageStats *page = &cache->pages[offset / JIT_GUEST_PAGE_SIZE];
    volatile uint32_t *target = (void *)(cache->write_alias + offset);
    if (!error && cache->write_protected) {
        // The host faults at 16 KiB granularity. This aligned store supplies the
        // write range so the unrelated 4 KiB slots can keep their translations.
        if (!try_store(target, word)) {
            error = cache->failed = EIO;
        } else {
            ++page->write_faults;
            if (mprotect(cache->write_alias, JIT_HOST_PAGE_SIZE, PROT_READ | PROT_WRITE)) {
                error = cache->failed = errno;
            } else {
                ++page->generation;
                *target = word;
                if (mprotect(cache->write_alias, JIT_HOST_PAGE_SIZE, PROT_READ))
                    error = cache->failed = errno;
            }
        }
    } else if (!error) {
        ++page->generation;
        *target = word;
    }
    pthread_mutex_unlock(&cache->lock);
    return error;
}

int jit_alias_call(JitAliasCache *cache, const void *guest_pc, int *result) {
    size_t page_offset = (uintptr_t)guest_pc - (uintptr_t)cache->read_alias;
    if (page_offset >= JIT_HOST_PAGE_SIZE || page_offset % JIT_GUEST_PAGE_SIZE) return EINVAL;
    pthread_mutex_lock(&cache->lock);
    int error = cache->failed;
    if (!error && !cache->write_protected) {
        if (mprotect(cache->write_alias, JIT_HOST_PAGE_SIZE, PROT_READ)) error = cache->failed = errno;
        else cache->write_protected = 1;
    }
    JitAliasPageStats *page = &cache->pages[page_offset / JIT_GUEST_PAGE_SIZE];
    unsigned char *entry = cache->code + page_offset;
    if (!error && page->published_generation != page->generation) {
        unsigned char bytes[JIT_GUEST_PAGE_SIZE];
        size_t length = cache->emit(cache->read_alias + page_offset, bytes, sizeof(bytes));
        if (!length || length > sizeof(bytes) || length % sizeof(uint32_t)) {
            error = ENOEXEC;
        } else {
            jit_publish(entry, bytes, length);
            page->published_generation = page->generation;
            ++page->publications;
        }
    }
    // Keep the old code live until this call returns. The probe's emitter only
    // accepts a bounded leaf function, so an execution lease is just this lock.
    if (!error) *result = ((int (*)(void))entry)();
    pthread_mutex_unlock(&cache->lock);
    return error;
}

JitAliasPageStats jit_alias_page_stats(JitAliasCache *cache, size_t page_offset) {
    if (page_offset >= JIT_HOST_PAGE_SIZE || page_offset % JIT_GUEST_PAGE_SIZE) return (JitAliasPageStats){0};
    pthread_mutex_lock(&cache->lock);
    JitAliasPageStats stats = cache->pages[page_offset / JIT_GUEST_PAGE_SIZE];
    pthread_mutex_unlock(&cache->lock);
    return stats;
}
