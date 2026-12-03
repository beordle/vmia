#include "threads.h"
#include "../core/sys_task.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static struct {
    SRWLOCK lock; // all of these
    WindowsGuestThread *threads;
    unsigned count;
    uint32_t last_tid;
} registry = {SRWLOCK_INIT, NULL, 0, 0};

static void link_thread(WindowsGuestThread *thread) {
    thread->next = registry.threads;
    registry.threads = thread;
    ++registry.count;
}

void windows_threads_start(WindowsGuestThread *main, KernelProcess *process) {
    *main = (WindowsGuestThread){.task = {.process = process}, .tid = (uint32_t)process->pid};
    AcquireSRWLockExclusive(&registry.lock);
    registry.last_tid = main->tid;
    link_thread(main);
    ReleaseSRWLockExclusive(&registry.lock);
}

uint32_t windows_thread_add(WindowsGuestThread *child, const WindowsGuestThread *parent) {
    kernel_task_clone(&child->task, &parent->task);
    AcquireSRWLockExclusive(&registry.lock);
    child->tid = ++registry.last_tid;
    link_thread(child);
    ReleaseSRWLockExclusive(&registry.lock);
    return child->tid;
}

unsigned windows_thread_remove(WindowsGuestThread *thread) {
    AcquireSRWLockExclusive(&registry.lock);
    WindowsGuestThread **link = &registry.threads;
    while (*link && *link != thread) link = &(*link)->next;
    if (*link) {
        *link = thread->next;
        --registry.count;
    }
    unsigned left = registry.count;
    ReleaseSRWLockExclusive(&registry.lock);
    return left;
}

unsigned windows_thread_count(void) {
    AcquireSRWLockShared(&registry.lock);
    unsigned count = registry.count;
    ReleaseSRWLockShared(&registry.lock);
    return count;
}

KernelTask *windows_thread_find(int32_t tid) {
    AcquireSRWLockShared(&registry.lock);
    WindowsGuestThread *thread = registry.threads;
    while (thread && thread->tid != (uint32_t)tid) thread = thread->next;
    ReleaseSRWLockShared(&registry.lock);
    return thread ? &thread->task : NULL;
}

void windows_threads_for_each(void (*visit)(KernelTask *task, void *context), void *context) {
    AcquireSRWLockShared(&registry.lock);
    for (WindowsGuestThread *thread = registry.threads; thread; thread = thread->next) visit(&thread->task, context);
    ReleaseSRWLockShared(&registry.lock);
}

void windows_thread_clear_tid(WindowsGuestThread *thread, KernelFutexTable *futex) {
    const GuestMemory *memory = thread->task.process->memory;
    uint64_t address = thread->clear_tid;
    if (!address || (address & 3) ||
        guest_memory_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_WRITE) != sizeof(uint32_t))
        return;
    __atomic_store_n((uint32_t *)guest_memory_data(memory, address), 0, __ATOMIC_RELEASE);
    kernel_futex_wake(futex, address, 1, 0, UINT32_MAX);
}
