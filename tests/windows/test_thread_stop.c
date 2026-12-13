// Stopping a process's other threads on Windows (kernel_signal_stop_others, core/task/sys_signal.h):
// a snapshot's freeze parks them and lets them go on, execve ends them. Real Windows threads play
// guest threads in the places a freeze finds them: running guest code, which the engine's kick
// brings to a safe point (windows_threads_set_kick); asleep in an interruptible host wait
// (windows_wait_interruptible); asleep in a kernel wait (core/event/waiter.h). Each goes where the
// Windows x64 worker goes when it reaches the kernel: it ends if it is exiting, and otherwise
// parks (kernel_signal_park) under the SIGNAL class's locks, as handle_syscall and
// shadow_safe_point do. Runs on Windows, or under Wine (tests/windows/run.sh).

#include "../core/check.h"
#include "abi/guest_abi.h"
#include "abi/x86_64/context.h"
#include "linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/event/waiter.h"
#include "host/win32/signals.h"
#include "host/win32/threads.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

enum { COMPUTING, HOST_WAIT, KERNEL_WAIT, THREADS };
enum { SETTLE_MS = 50, PATIENCE_MS = 5000 };

typedef struct {
    WindowsGuestThread guest; // first: the kick finds the thread from it
    int kind;
    HANDLE host;
    volatile LONG kicked;   // the engine was asked for a safe point
    volatile LONG progress; // guest work done, or waits ended
} Thread;

static KernelProcess process;
static WindowsGuestThread main_thread;
static Thread threads[THREADS];
static HANDLE never; // an event no one sets: what the host wait sleeps on

static void kick(WindowsGuestThread *guest) { InterlockedExchange(&((Thread *)guest)->kicked, 1); }

static DWORD WINAPI run(void *argument) {
    Thread *thread = argument;
    KernelTask *task = &thread->guest.task;
    KernelThreadBlocker asleep;
    kernel_blocker_init(&asleep);
    kernel_current = task;
    for (;;) {
        if (thread->kind == COMPUTING) {
            while (!InterlockedExchange(&thread->kicked, 0)) InterlockedIncrement(&thread->progress);
        } else {
            int woken = thread->kind == HOST_WAIT ? windows_wait_interruptible(&never, 1, INFINITE)
                                                  : kernel_blocker_wait_interruptible(&asleep, -1);
            if (woken == -LINUX_EINTR) InterlockedIncrement(&thread->progress);
        }
        // Where it reaches the kernel: a safe point, or a system call's end.
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        if (task->exiting) {
            kernel_task_unlink(task);
            kernel_lock_release(task);
            break;
        }
        GuestContext regs = {0};
        kernel_signal_park(task, &regs);
        kernel_lock_release(task);
    }
    kernel_blocker_destroy(&asleep);
    windows_thread_remove(&thread->guest);
    return 0;
}

static void start_threads(void) {
    for (int kind = 0; kind < THREADS; ++kind) {
        Thread *thread = &threads[kind];
        thread->kind = kind;
        // A thread as pthread_create makes one: it shares the files and the file system.
        windows_thread_add(&thread->guest, &main_thread, 0, KERNEL_CLONE_FILES | KERNEL_CLONE_FS);
        // As clone links a thread: under its locks, once it can be interrupted.
        kernel_lock_acquire(&main_thread.task, KSYS_LOCK_ALL);
        kernel_task_link(&thread->guest.task);
        kernel_lock_release(&main_thread.task);
        thread->host = CreateThread(NULL, 0, run, thread, 0, NULL);
        CHECK(thread->host != NULL);
    }
}

static LONG progress(int kind) { return InterlockedCompareExchange(&threads[kind].progress, 0, 0); }

static int all_parked(void) {
    for (int kind = 0; kind < THREADS; ++kind)
        if (!threads[kind].guest.task.parked) return 0;
    return 1;
}

// Freezes the process as a snapshot's control thread does, with a task of its own outside the
// thread list, and checks that no thread moves until it thaws.
static void freeze_and_thaw(LONG before[THREADS]) {
    KernelTask freezer = {.process = &process};
    kernel_lock_acquire(&freezer, KSYS_LOCK_SIGNAL);
    kernel_signal_freeze(&freezer);
    CHECK(all_parked());
    for (int kind = 0; kind < THREADS; ++kind) before[kind] = progress(kind);
    Sleep(SETTLE_MS);
    CHECK(all_parked());
    for (int kind = 0; kind < THREADS; ++kind) CHECK_EQ(progress(kind), before[kind]);
    kernel_signal_thaw(&process);
    kernel_lock_release(&freezer);
}

static void test_park_and_resume(void) {
    LONG first[THREADS], second[THREADS];
    // The threads are running or asleep before the first freeze.
    ULONGLONG deadline = GetTickCount64() + PATIENCE_MS;
    while (!progress(COMPUTING) && GetTickCount64() < deadline) Sleep(1);
    Sleep(SETTLE_MS);
    freeze_and_thaw(first);
    // Every waiting thread was woken to park; the computing one goes on once thawed.
    CHECK(first[HOST_WAIT] >= 1);
    CHECK(first[KERNEL_WAIT] >= 1);
    deadline = GetTickCount64() + PATIENCE_MS;
    while (progress(COMPUTING) == first[COMPUTING] && GetTickCount64() < deadline) Sleep(1);
    CHECK(progress(COMPUTING) > first[COMPUTING]);
    // The waiting ones went back to sleep, so a second freeze wakes them again.
    Sleep(SETTLE_MS);
    freeze_and_thaw(second);
    CHECK(second[COMPUTING] > first[COMPUTING]);
    CHECK(second[HOST_WAIT] > first[HOST_WAIT]);
    CHECK(second[KERNEL_WAIT] > first[KERNEL_WAIT]);
}

// execve from the first thread: the same primitive ends the others.
static void test_end(void) {
    KernelTask *task = &main_thread.task;
    kernel_lock_acquire(task, KSYS_LOCK_ALL);
    kernel_task_link(task);
    CHECK_EQ(kernel_exec_end_threads(task, &(KernelProgram){0}), 0); // in place: no park window
    CHECK(process.tasks == task && !task->next_task);
    kernel_lock_release(task);
    for (int kind = 0; kind < THREADS; ++kind) {
        CHECK_EQ(WaitForSingleObject(threads[kind].host, PATIENCE_MS), WAIT_OBJECT_0);
        CloseHandle(threads[kind].host);
    }
    CHECK_EQ(windows_thread_count(), 1);
}

int main(void) {
    static const Host host = {.thread = &windows_host_thread, .proc = &windows_host_proc};
    process = (KernelProcess){.pid = 100, .machine = GUEST_X86_64, .abi = &guest_abi_x86_64, .host = &host};
    kernel_locks_init(&process.locks);
    CHECK_EQ(windows_signals_init(&kernel_block_hooks, NULL), 0);
    windows_threads_start(&main_thread, &process);
    windows_threads_set_kick(kick);
    never = CreateEventW(NULL, TRUE, FALSE, NULL);
    kernel_current = &main_thread.task;
    start_threads();
    test_park_and_resume();
    test_end();
    return check_result();
}
