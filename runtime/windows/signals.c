#include "signals.h"
#include "threads.h"
#include "../core/errno_map.h"
#include "../core/host_sync.h"
#include "../core/sys_signal.h"
#include "../core/waiter.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>

enum { SIGSTOP_ = 19, SIGTSTP_ = 20, SIGTTIN_ = 21, SIGTTOU_ = 22 };

// A process's mailbox: what other processes send it. It holds no pointers, so it works mapped
// anywhere.
typedef struct {
    KernelSignalQueue queue;
} Mailbox;

static struct {
    KernelProcess *process;
    KernelBlockHooks block;
    KernelMutex lock;   // with `changed`: threads waiting for signals
    KernelCond changed;
    Mailbox *mailbox;
    HANDLE arrived;     // set when another process posts to the mailbox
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

static void mailbox_names(int64_t host, wchar_t mapping[WINDOWS_OBJECT_NAME_CHARS],
                          wchar_t event[WINDOWS_OBJECT_NAME_CHARS]) {
    windows_object_name(mapping, L"elfrun-signals-%lld", (long long)host);
    windows_object_name(event, L"elfrun-signals-%lld-event", (long long)host);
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

// Windows cannot stop a process: the stop signals do nothing. Any other default action ends it.
static void default_action(int signal) {
    if (signal == SIGSTOP_ || signal == SIGTSTP_ || signal == SIGTTIN_ || signal == SIGTTOU_) return;
    fflush(NULL);
    TerminateProcess(GetCurrentProcess(), windows_signal_exit_code(signal));
}

// Posts `info` to the mailbox of the worker with Windows process id `host`. Signal 0 only checks
// that the process is there.
static int64_t post_to_mailbox(int64_t host, const LinuxSignalfdSiginfo *info) {
    wchar_t mapping_name[WINDOWS_OBJECT_NAME_CHARS], event_name[WINDOWS_OBJECT_NAME_CHARS];
    mailbox_names(host, mapping_name, event_name);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_WRITE, FALSE, mapping_name);
    if (!mapping) {
        // A fork child opens its mailbox as it starts: a signal sent before then waits for it,
        // as one sent on Linux is pending from the start (for a while: a process that is no
        // worker never opens one).
        enum { STARTUP_MS = 10000 };
        HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)host);
        if (!process) return -LINUX_ESRCH;
        ULONGLONG deadline = GetTickCount64() + STARTUP_MS;
        while (!(mapping = OpenFileMappingW(FILE_MAP_WRITE, FALSE, mapping_name)) && GetTickCount64() < deadline &&
               WaitForSingleObject(process, 1) == WAIT_TIMEOUT) {}
        CloseHandle(process);
        if (!mapping) return -LINUX_ESRCH;
    }
    int64_t result = 0;
    if (info->ssi_signo) {
        Mailbox *mailbox = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Mailbox));
        HANDLE arrived = OpenEventW(EVENT_MODIFY_STATE, FALSE, event_name);
        if (!mailbox || !arrived) result = -LINUX_ESRCH;
        else if (kernel_signal_queue_post(&mailbox->queue, info) < 0 && info->ssi_code != LINUX_SI_USER)
            result = -LINUX_EAGAIN;
        if (!result) SetEvent(arrived);
        if (arrived) CloseHandle(arrived);
        if (mailbox) UnmapViewOfFile(mailbox);
    }
    CloseHandle(mapping);
    return result;
}

// Posting, with the registry locked so that the receivers stay: the threads a signal is for
// wake from an interruptible wait (windows_thread_interrupt), as Windows interrupts none of them.
typedef struct {
    KernelProcess *process;
    KernelTask *poster; // the receiver of a process-directed signal, as kernel_signal_post takes it
    int32_t tid;        // the thread a thread-directed signal is for; 0 for the process
    const LinuxSignalfdSiginfo *info;
    int64_t result;
    KernelTask *chosen; // the receiver a process-directed signal goes to (choose_receiver)
    int posted;
} Posting;

static void interrupt_thread(KernelTask *task, void *context) {
    (void)context;
    windows_thread_interrupt(task);
}

static void post_to_thread(KernelTask *task, void *context) {
    Posting *posting = context;
    if (posting->result != -LINUX_ESRCH || windows_thread_tid(task) != posting->tid) return;
    // The kernel interrupts the thread when it may take the signal (HostThread.interrupt).
    posting->result = kernel_signal_post(posting->process, task, HOST_SIGNAL_THREAD, posting->info);
}

// A process-directed signal goes to a thread that does not block it, the poster when it can take
// it, as Linux's complete_signal chooses: one that comes from another process has no poster, and
// with no receiver the kernel would carry out its default action even while every thread blocks
// it. The choice and the posting are made with the registry locked, so the receiver stays.
static void choose_receiver(KernelTask *task, void *context) {
    Posting *posting = context;
    uint64_t bit = UINT64_C(1) << (posting->info->ssi_signo - 1);
    if (!posting->chosen || ((posting->chosen->signal_mask & bit) && !(task->signal_mask & bit))) posting->chosen = task;
}

static void post_to_chosen(KernelTask *task, void *context) {
    Posting *posting = context;
    if (task != posting->chosen || posting->posted) return;
    posting->result = kernel_signal_post(posting->process, task, HOST_SIGNAL_PROCESS, posting->info);
    posting->posted = 1;
}

static int64_t post(Posting posting) {
    if (posting.tid) {
        posting.result = -LINUX_ESRCH;
        windows_threads_for_each(post_to_thread, &posting);
        return posting.result;
    }
    posting.chosen = posting.poster;
    if (posting.info->ssi_signo >= 1 && posting.info->ssi_signo <= 64) {
        windows_threads_for_each(choose_receiver, &posting);
        if (posting.chosen != posting.poster) windows_threads_for_each(post_to_chosen, &posting);
    }
    if (!posting.posted) posting.result = kernel_signal_post(posting.process, posting.poster, HOST_SIGNAL_PROCESS, posting.info);
    windows_threads_for_each(interrupt_thread, NULL);
    return posting.result;
}

static int64_t send_signal(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                           const LinuxSignalfdSiginfo *info) {
    KernelProcess *process = sender->process;
    int32_t self = (int32_t)GetCurrentProcessId();
    if (kind == HOST_SIGNAL_THREAD) {
        if (group && group != self) return post_to_mailbox(group, info);
        return post((Posting){.process = process, .tid = target, .info = info});
    }
    // Without a process table (the ARM64 worker), there are no process groups: this process is its own.
    if (target == 0 || target == -1 || target == self || target == -self)
        return post((Posting){.process = process, .poster = sender, .info = info});
    return post_to_mailbox(target < 0 ? -target : target, info);
}

void windows_signal_post(const LinuxSignalfdSiginfo *info) {
    post((Posting){.process = signals.process, .info = info});
}

int64_t windows_signal_post_to(int64_t host, const LinuxSignalfdSiginfo *info) {
    if (host == (int64_t)GetCurrentProcessId()) return post((Posting){.process = signals.process, .info = info});
    return post_to_mailbox(host, info);
}

// The kernel interrupts threads of the process list (KernelProcess.tasks) for the signals it
// passes on to them and for execve, which ends them (core/sys_process.h).
static const HostThread host_thread = {
    .wait_signal = wait_signal, .signal_posted = signal_posted, .interrupt = windows_thread_interrupt};
static const HostProc host_proc = {.default_action = default_action, .send_signal = send_signal};
static const Host host = {.thread = &host_thread, .proc = &host_proc};

// ---- The mailbox --------------------------------------------------------------------------------

// Hands what other processes sent to the kernel, as signals to the process. One thread at a time:
// a signal taken from the mailbox is posted before another thread finds the mailbox empty.
static SRWLOCK draining = SRWLOCK_INIT;

static void drain(void) {
    AcquireSRWLockExclusive(&draining);
    LinuxSignalfdSiginfo info;
    while (kernel_signal_queue_take(&signals.mailbox->queue, ~UINT64_C(0), &info))
        post((Posting){.process = signals.process, .info = &info});
    ReleaseSRWLockExclusive(&draining);
}

static DWORD WINAPI drain_mailbox(void *argument) {
    (void)argument;
    for (;;) {
        if (WaitForSingleObject(signals.arrived, INFINITE) != WAIT_OBJECT_0) return 1;
        drain();
    }
}

void windows_signals_receive(void) {
    if (signals.mailbox) drain();
}

int windows_signals_init(KernelProcess *process, const KernelBlockHooks *block) {
    signals.process = process;
    signals.block = *block;
    kernel_mutex_init(&signals.lock);
    kernel_cond_init(&signals.changed);
    process->host = &host;
    wchar_t mapping_name[WINDOWS_OBJECT_NAME_CHARS], event_name[WINDOWS_OBJECT_NAME_CHARS];
    mailbox_names(GetCurrentProcessId(), mapping_name, event_name);
    // The event first: a sender that finds the mailbox finds it too. A new mailbox is empty
    // (zeroed), and what a sender posts once it is there stays; one left by a process this
    // Windows process id named before is emptied.
    signals.arrived = CreateEventW(NULL, FALSE, FALSE, event_name);
    if (!signals.arrived) return -1;
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(Mailbox),
                                        mapping_name);
    if (!mapping) return -1;
    int stale = GetLastError() == ERROR_ALREADY_EXISTS;
    signals.mailbox = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Mailbox));
    if (!signals.mailbox) return -1;
    if (stale) kernel_signal_queue_clear(&signals.mailbox->queue);
    HANDLE thread = CreateThread(NULL, 64 * 1024, drain_mailbox, NULL, 0, NULL);
    if (!thread) return -1;
    CloseHandle(thread);
    return 0;
}
