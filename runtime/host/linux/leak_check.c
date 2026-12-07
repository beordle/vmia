#include "host/linux/leak_check.h"

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

// LeakSanitizer's interface (sanitizer/lsan_interface.h), declared here so that a build without a
// sanitizer needs none of its headers; null where it is not linked.
extern int __lsan_do_recoverable_leak_check(void) __attribute__((weak));
extern void __lsan_register_root_region(const void *start, size_t size) __attribute__((weak));

// The thread that forked this process and its stack, as host_leak_forked found them; none in the
// first process, whose threads the sanitizer knows.
static pthread_t forked_thread;
static uintptr_t forked_stack, forked_stack_end;

void host_leak_forked(void) {
    forked_stack = forked_stack_end = 0;
    if (!__lsan_register_root_region) return;
    pthread_attr_t attributes;
    if (pthread_getattr_np(pthread_self(), &attributes)) return;
    void *base;
    size_t size;
    if (!pthread_attr_getstack(&attributes, &base, &size)) {
        forked_thread = pthread_self();
        forked_stack = (uintptr_t)base;
        forked_stack_end = forked_stack + size;
    }
    pthread_attr_destroy(&attributes);
}

int host_leak_check(void) {
    if (!__lsan_do_recoverable_leak_check) return 0;
    if (forked_stack_end) {
        // From the caller's frame up when it is that thread, as the sanitizer scans a stack: the
        // words below are dead frames, whose stale pointers would hide a leak. Another thread's
        // stack all of it, as far as it is still mapped (the sanitizer skips what is not).
        volatile unsigned char here = 0;
        uintptr_t low = forked_stack;
        if (pthread_equal(pthread_self(), forked_thread) && (uintptr_t)&here > low && (uintptr_t)&here < forked_stack_end)
            low = (uintptr_t)&here;
        __lsan_register_root_region((const void *)low, forked_stack_end - low);
        forked_stack_end = 0; // once: a second check would count the region twice
    }
    return __lsan_do_recoverable_leak_check();
}
