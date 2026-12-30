#include "signals.h"
#include "threads.h"
#include "host/win32/errno_map.h"
#include "../../core/host_sync.h"
#include "core/task/sys_signal.h"
#include "core/event/waiter.h"
#include "core/instance/process_table.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <process.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

enum { SIGSTOP_ = 19, SIGTSTP_ = 20, SIGTTIN_ = 21, SIGTTOU_ = 22 };

static struct {
    KernelBlockHooks block;
    KernelMutex lock; // with `changed`: threads waiting for signals
    KernelCond changed;
} signals;

static wchar_t object_namespace[WINDOWS_OBJECT_NAME_CHARS / 2] = L"Local\\";

void windows_objects_set_namespace(const wchar_t *prefix) {
    swprintf(object_namespace, sizeof(object_namespace) / sizeof(*object_namespace), L"%ls", prefix);
}

void windows_object_name(wchar_t name[WINDOWS_OBJECT_NAME_CHARS], const wchar_t *format, ...) {
    int length = swprintf(name, WINDOWS_OBJECT_NAME_CHARS, L"%ls", object_namespace);
    va_list arguments;
    va_start(arguments, format);
    vswprintf(name + length, WINDOWS_OBJECT_NAME_CHARS - (size_t)length, format, arguments);
    va_end(arguments);
}

// ---- HostThread ---------------------------------------------------------------------------------

static int wait_signal(KernelProcess *process, uint32_t seen, int64_t *timeout_ns) {
    const KernelBlockHooks *block = &signals.block;
    if (block->unlock_before_sleep) block->unlock_before_sleep(block->ctx);
    int64_t start = kernel_clock_monotonic_ns();
    int result = 0;
    kernel_mutex_lock(&signals.lock);
    while (!result && atomic_load(&process->signal_events) == seen) {
        if (!timeout_ns) kernel_cond_wait(&signals.changed, &signals.lock);
        else result = kernel_cond_wait_ns(&signals.changed, &signals.lock,
                                          *timeout_ns - (kernel_clock_monotonic_ns() - start));
    }
    kernel_mutex_unlock(&signals.lock);
    if (timeout_ns) *timeout_ns -= kernel_clock_monotonic_ns() - start;
    if (block->lock_after_sleep) block->lock_after_sleep(block->ctx);
    return result == -LINUX_ETIMEDOUT ? result : 0;
}

static void signal_posted(KernelProcess *process) {
    (void)process;
    kernel_mutex_lock(&signals.lock);
    kernel_cond_broadcast(&signals.changed);
    kernel_mutex_unlock(&signals.lock);
}

// ---- HostProc -----------------------------------------------------------------------------------

// The kernel handles job stops at guest safe points.
static void default_action(int signal) {
    if (signal == SIGSTOP_ || signal == SIGTSTP_ || signal == SIGTTIN_ || signal == SIGTTOU_) return;
    fflush(NULL);
    // As an exit (host/win32/guest.c, exit_process): the instance's table is never left locked,
    // nor a change in it untold, by a worker a signal ends.
    kernel_ptable_exit_begin(NULL);
    TerminateProcess(GetCurrentProcess(), windows_signal_exit_code(signal));
}

static void job_stopped(KernelProcess *process, int signal) {
    // Guest threads park cooperatively. The host broker stays runnable.
    (void)process;
    (void)signal;
}

// The kernel interrupts threads of the process list (KernelProcess.tasks) for the signals it
// passes on to them and for execve, which ends them (core/task/sys_process.h).
// HostThread.named: the calling thread's description (SetThreadDescription, Windows 10 1607 and
// later; looked up each time, a rare call, so that older systems keep the thread unnamed), which
// debuggers and profilers show.
static void named(KernelTask *task, const char *name) {
    (void)task;
    typedef HRESULT(WINAPI * Describe)(HANDLE, PCWSTR);
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    Describe describe = kernel32 ? (Describe)(void (*)(void))GetProcAddress(kernel32, "SetThreadDescription") : NULL;
    WCHAR wide[16];
    if (describe && MultiByteToWideChar(CP_UTF8, 0, name, -1, wide, 16) > 0)
        describe(GetCurrentThread(), wide);
}

// HostThread.start: a thread of the worker that is no guest thread (none of the registry's), so that
// no guest signal is posted to it.
typedef struct {
    void (*run)(void *argument);
    void *argument;
} KernelThreadStart;

static unsigned __stdcall kernel_thread_main(void *start) {
    KernelThreadStart begun = *(KernelThreadStart *)start;
    free(start);
    begun.run(begun.argument);
    return 0;
}

static int start_kernel_thread(void (*run)(void *argument), void *argument) {
    KernelThreadStart *start = malloc(sizeof(*start));
    if (!start) return -LINUX_ENOMEM;
    *start = (KernelThreadStart){run, argument};
    uintptr_t thread = _beginthreadex(NULL, 0, kernel_thread_main, start, 0, NULL);
    if (!thread) {
        free(start);
        return -LINUX_EAGAIN;
    }
    CloseHandle((HANDLE)thread);
    return 0;
}

// HostThread.sleep_until: a high-resolution waitable timer (where Windows has them, else an ordinary
// one), which a condition variable's millisecond timeouts would not be, ended early by the thread's
// interrupt (windows_wait_interruptible).
static int sleep_until(KernelTask *task, int64_t deadline_ns) {
    (void)task; // kernel_current, whose interrupt the wait watches
    int64_t left = deadline_ns - kernel_clock_monotonic_ns();
    if (left <= 0) return 0;
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    if (!timer) return -LINUX_ENOMEM;
    LARGE_INTEGER due = {.QuadPart = -((left + 99) / 100)}; // relative, in 100 ns
    int result = -LINUX_EIO;
    if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) {
        result = windows_wait_interruptible(&timer, 1, INFINITE);
        if (result > 0 || (result < 0 && result != -LINUX_EINTR)) result = -LINUX_EIO;
    }
    CloseHandle(timer);
    return result;
}

// HostThread.barrier: the system interrupts every processor that runs a thread of this process.
static unsigned barriers(KernelTask *task) {
    (void)task;
    return HOST_BARRIER_PROCESS;
}

static int64_t barrier(KernelTask *task, unsigned whose) {
    (void)task, (void)whose;
    FlushProcessWriteBuffers();
    return 0;
}

const HostThread windows_host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted,
                                        .interrupt = windows_thread_interrupt, .start = start_kernel_thread,
                                        .named = named, .sleep_until = sleep_until,
                                        .barriers = barriers, .barrier = barrier};
HostProc windows_host_proc = {.default_action = default_action, .job_stopped = job_stopped}; // and start_exec

void windows_signals_set_end_alone(int (*end_alone)(KernelProcess *process, int signal)) {
    windows_host_proc.end_alone = end_alone;
}

int windows_signals_init(const KernelBlockHooks *block,
                         int64_t (*start_exec)(KernelTask *task, int32_t pid, const struct KernelHandoff *record,
                                              struct KernelExecStart *start)) {
    windows_host_proc.start_exec = start_exec;
    signals.block = *block;
    kernel_mutex_init(&signals.lock);
    kernel_cond_init(&signals.changed);
    return 0;
}
