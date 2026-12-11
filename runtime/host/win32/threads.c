#include "threads.h"
#include "host/win32/errno_map.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/seccomp.h"
#include "core/event/waiter.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <string.h>

static struct {
    SRWLOCK lock; // all of these
    WindowsGuestThread *threads;
    unsigned count;
    uint32_t last_tid;
    void (*kick)(WindowsGuestThread *thread);
} registry = {SRWLOCK_INIT, NULL, 0, 0, NULL};

static WindowsGuestThread *of(const KernelTask *task) {
    return (WindowsGuestThread *)((char *)task - offsetof(WindowsGuestThread, task));
}

static void link_thread(WindowsGuestThread *thread) {
    thread->interrupt = CreateEventW(NULL, FALSE, FALSE, NULL);
    thread->io = CreateEventW(NULL, TRUE, FALSE, NULL);
    thread->next = registry.threads;
    registry.threads = thread;
    ++registry.count;
}

void windows_threads_start(WindowsGuestThread *main, KernelProcess *process) {
    main->task.process = process;
    kernel_task_set_tid(&main->task, process->pid);
    main->tid = (uint32_t)process->pid;
    AcquireSRWLockExclusive(&registry.lock);
    if (main->tid > registry.last_tid) registry.last_tid = main->tid;
    link_thread(main);
    ReleaseSRWLockExclusive(&registry.lock);
}

int32_t windows_thread_add(WindowsGuestThread *child, const WindowsGuestThread *parent, uint32_t tid, uint64_t flags) {
    kernel_task_clone(&child->task, &parent->task, 1);
    int error = kernel_task_clone_files(&child->task, &parent->task, flags);
    if (error) {
        kernel_task_release(&child->task);
        return error;
    }
    AcquireSRWLockExclusive(&registry.lock);
    child->tid = tid ? tid : ++registry.last_tid;
    child->task.tid = (int32_t)child->tid;
    link_thread(child);
    ReleaseSRWLockExclusive(&registry.lock);
    return child->tid;
}

// The threads of the registry that run in `memory`: those of one guest process (its vfork children's
// among them), of which a host process may run several.
static unsigned count_of(const GuestMemory *memory) {
    unsigned count = 0;
    for (const WindowsGuestThread *other = registry.threads; other; other = other->next)
        if (other->task.process && other->task.process->memory == memory) ++count;
    return count;
}

unsigned windows_thread_remove(WindowsGuestThread *thread) {
    const GuestMemory *memory = thread->task.process ? thread->task.process->memory : NULL;
    AcquireSRWLockExclusive(&registry.lock);
    WindowsGuestThread **link = &registry.threads;
    while (*link && *link != thread) link = &(*link)->next;
    if (*link) {
        *link = thread->next;
        --registry.count;
        if (thread->interrupt) CloseHandle(thread->interrupt);
        thread->interrupt = NULL;
        if (thread->io) CloseHandle(thread->io);
        thread->io = NULL;
    }
    unsigned left = count_of(memory);
    ReleaseSRWLockExclusive(&registry.lock);
    kernel_task_release(&thread->task);
    return left;
}

unsigned windows_thread_count(void) {
    AcquireSRWLockShared(&registry.lock);
    unsigned count = registry.count;
    ReleaseSRWLockShared(&registry.lock);
    return count;
}

void windows_thread_clear_tid(WindowsGuestThread *thread, KernelFutexTable *futex) {
    const GuestMemory *memory = thread->task.process->memory;
    uint64_t address = thread->clear_tid;
    if (!address || (address & 3) ||
        guest_memory_piece_prefix(memory, (GuestAddress){address}, sizeof(uint32_t), GUEST_WRITE) != sizeof(uint32_t))
        return;
    __atomic_store_n((uint32_t *)guest_memory_data(memory, address), 0, __ATOMIC_RELEASE);
    kernel_futex_wake_word(futex, memory, address, 1);
}

void windows_threads_set_kick(void (*kick)(WindowsGuestThread *thread)) { registry.kick = kick; }

void windows_thread_interrupt(KernelTask *task) {
    kernel_task_interrupt(task);
    if (of(task)->interrupt) SetEvent(of(task)->interrupt);
    if (registry.kick) registry.kick(of(task));
}

void *windows_thread_io_event(void) {
    return kernel_current ? of(kernel_current)->io : NULL;
}

int windows_wait_interruptible(void *const *objects, unsigned count, unsigned long timeout_ms) {
    KernelTask *task = kernel_current;
    HANDLE interrupt = task ? of(task)->interrupt : NULL;
    HANDLE waited[MAXIMUM_WAIT_OBJECTS];
    if (count >= MAXIMUM_WAIT_OBJECTS) return -LINUX_EINVAL;
    memcpy(waited, objects, count * sizeof(*waited));
    if (interrupt) waited[count] = interrupt;
    ULONGLONG deadline = timeout_ms == INFINITE ? 0 : GetTickCount64() + timeout_ms;
    for (;;) {
        // The event stays set from a signal posted before: the check below and the wait see it.
        if (interrupt && kernel_signal_deliverable(task)) return -LINUX_EINTR;
        DWORD left = INFINITE;
        if (timeout_ms != INFINITE) {
            ULONGLONG now = GetTickCount64();
            left = now >= deadline ? 0 : (DWORD)(deadline - now);
        }
        DWORD result = WaitForMultipleObjects(count + (interrupt != NULL), waited, FALSE, left);
        if (result < WAIT_OBJECT_0 + count) return (int)(result - WAIT_OBJECT_0);
        if (result == WAIT_TIMEOUT) return -LINUX_ETIMEDOUT;
        if (result != WAIT_OBJECT_0 + count) return -LINUX_EINVAL;
        // Interrupted: by a signal this thread takes (above), or one another thread took first.
    }
}
