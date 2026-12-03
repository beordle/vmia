#ifndef ELF_RUNTIME_WINDOWS_THREADS_H
#define ELF_RUNTIME_WINDOWS_THREADS_H

// The guest threads of a Windows worker's process: each one's kernel task and tid, in a registry
// that hands out tids, counts the threads and visits them (for the signals sent to them,
// windows/signals.c). Each worker embeds a WindowsGuestThread in its own thread object.

#include "../core/futex.h"
#include "../core/task.h"

#include <stddef.h>

typedef struct WindowsGuestThread {
    KernelTask task;
    uint32_t tid;
    // CLONE_CHILD_CLEARTID and set_tid_address: the guest's tid word, zeroed and woken at exit.
    uint64_t clear_tid;
    struct WindowsGuestThread *next; // in the registry
} WindowsGuestThread;

// The process's first thread, whose tid is the pid: the registry's only one.
void windows_threads_start(WindowsGuestThread *main, KernelProcess *process);

// A thread `parent` creates (core/sys_task.h, kernel_task_clone): registered under a new tid,
// which it returns. Its clear_tid is the caller's to set.
uint32_t windows_thread_add(WindowsGuestThread *child, const WindowsGuestThread *parent);

// `thread` leaves the registry, as when it exits or could not be started. Returns the number of
// threads left; 0 means the process is over.
unsigned windows_thread_remove(WindowsGuestThread *thread);

// How many threads the process has.
unsigned windows_thread_count(void);

// The tid of a registered thread's task.
static inline int32_t windows_thread_tid(const KernelTask *task) {
    return (int32_t)((const WindowsGuestThread *)((const char *)task - offsetof(WindowsGuestThread, task)))->tid;
}

// Calls `visit` for each registered thread, with the registry locked: `visit` neither adds nor
// removes threads, and takes no lock a thread holds while it adds or removes one.
void windows_threads_for_each(void (*visit)(KernelTask *task, void *context), void *context);

// A thread's exit, before windows_thread_remove: its clear_tid word becomes 0 and one waiter on
// it wakes. The caller keeps guest memory mapped meanwhile.
void windows_thread_clear_tid(WindowsGuestThread *thread, KernelFutexTable *futex);

#endif
