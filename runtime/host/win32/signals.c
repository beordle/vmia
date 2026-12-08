#include "signals.h"
#include "threads.h"
#include "host/win32/errno_map.h"
#include "../../core/host_sync.h"
#include "core/task/sys_signal.h"
#include "core/event/waiter.h"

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

static const HostThread host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted,
                                       .interrupt = windows_thread_interrupt, .start = start_kernel_thread,
                                       .named = named};
static HostProc host_proc = {.default_action = default_action, .job_stopped = job_stopped}; // and start_exec
static const Host host = {.thread = &host_thread, .proc = &host_proc};

void windows_signals_set_end_alone(int (*end_alone)(KernelProcess *process, int signal)) {
    host_proc.end_alone = end_alone;
}

int windows_signals_init(KernelProcess *process, const KernelBlockHooks *block,
                         int64_t (*start_exec)(KernelTask *task, int32_t pid, const struct KernelHandoff *record,
                                              struct KernelExecStart *start)) {
    host_proc.start_exec = start_exec;
    signals.block = *block;
    kernel_mutex_init(&signals.lock);
    kernel_cond_init(&signals.changed);
    process->host = &host;
    return 0;
}
