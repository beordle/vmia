#ifndef ELF_RUNTIME_WINDOWS_THREADS_H
#define ELF_RUNTIME_WINDOWS_THREADS_H

// The guest threads of a Windows worker's process: each one's kernel task and tid, in a registry
// that hands out tids and counts the threads. Each worker embeds a WindowsGuestThread in its own thread object.
// A host process may run several guest processes (refactor/22-single-process.md, section 15): the
// registry holds the threads of all of them, and counts them by the memory they run in.

#include "core/event/futex.h"
#include "core/task/task.h"

#include <stddef.h>

typedef struct WindowsGuestThread {
    KernelTask task;
    // The tid it was registered with: its host identity, which signals for it name. Its task's tid
    // (KernelTask.tid) is the same until execve makes the thread its process's first.
    uint32_t tid;
    // CLONE_CHILD_CLEARTID and set_tid_address: the guest's tid word, zeroed and woken at exit.
    uint64_t clear_tid;
    // Set when a signal is posted that the thread may take, which ends its interruptible host
    // waits (windows_wait_interruptible). The registry makes and closes it.
    void *interrupt;
    // The manual-reset event its overlapped host I/O completes on (windows_thread_io_event).
    void *io;
    struct WindowsGuestThread *next; // in the registry
} WindowsGuestThread;

// A process's first thread, whose tid is the pid. What its task holds already (the credentials and
// name kernel_process_start, kernel_process_forked or a fork in the host process gave it) stays;
// the rest of `main` is the caller's to have zeroed.
void windows_threads_start(WindowsGuestThread *main, KernelProcess *process);

// A thread `parent` creates (core/task/sys_task.h, kernel_task_clone): registered under `tid`, the
// process table's, or with 0 a new tid of the registry's own, which it returns. Its clear_tid is
// the caller's to set.
int32_t windows_thread_add(WindowsGuestThread *child, const WindowsGuestThread *parent, uint32_t tid, uint64_t flags);

// `thread` leaves the registry, as when it exits or could not be started. Returns the number of
// threads left that run in its process's memory; 0 means the process is over.
unsigned windows_thread_remove(WindowsGuestThread *thread);

// How many threads the process has.
unsigned windows_thread_count(void);

// A signal was posted that `task` may take, or it is to end (HostThread.interrupt): its
// interruptible wait, kernel (core/event/waiter.h) or host (windows_wait_interruptible), ends, and guest
// code it runs stops at a safe point where the engine can deliver signals
// (windows_threads_set_kick). Called with the registry locked, or with the thread in its
// process's thread list (KernelProcess.tasks) under that list's locks, so that the thread stays.
void windows_thread_interrupt(KernelTask *task);

// The engine's part of windows_thread_interrupt: brings a thread that runs guest code to a safe
// point. Called with the registry locked, from another thread or the thread itself. Optional:
// without it, a thread takes its signals when its current system call ends.
void windows_threads_set_kick(void (*kick)(WindowsGuestThread *thread));

// Waits like WaitForMultipleObjects for any of `objects` (at most 63), or until a signal the
// calling guest thread can take is posted: the index of the object, -LINUX_ETIMEDOUT once
// `timeout_ms` (INFINITE: none) passes, or -LINUX_EINTR. Without a calling guest thread, it
// cannot be interrupted.
int windows_wait_interruptible(void *const *objects, unsigned count, unsigned long timeout_ms);

// The calling guest thread's event for overlapped host I/O, owned by the registry; NULL without
// a calling guest thread.
void *windows_thread_io_event(void);

// A thread's exit, before windows_thread_remove: its clear_tid word becomes 0 and one waiter on
// it wakes. The caller keeps guest memory mapped meanwhile.
void windows_thread_clear_tid(WindowsGuestThread *thread, KernelFutexTable *futex);

#endif
