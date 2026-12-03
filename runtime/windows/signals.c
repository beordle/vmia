#include "signals.h"
#include "threads.h"
#include "../core/errno_map.h"
#include "../core/host_sync.h"
#include "../core/sys_signal.h"
#include "../core/waiter.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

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

static void mailbox_names(int32_t pid, wchar_t mapping[64], wchar_t event[64]) {
    swprintf(mapping, 64, L"Local\\elfrun-signals-%ld", (long)pid);
    swprintf(event, 64, L"Local\\elfrun-signals-%ld-event", (long)pid);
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

// Posts `info` to process `pid`'s mailbox. Signal 0 only checks that the process is there.
static int64_t post_to_mailbox(int32_t pid, const LinuxSignalfdSiginfo *info) {
    wchar_t mapping_name[64], event_name[64];
    mailbox_names(pid, mapping_name, event_name);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_WRITE, FALSE, mapping_name);
    if (!mapping) return -LINUX_ESRCH;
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
} Posting;

static void interrupt_thread(KernelTask *task, void *context) {
    (void)context;
    windows_thread_interrupt(task);
}

static void post_to_thread(KernelTask *task, void *context) {
    Posting *posting = context;
    if (posting->result != -LINUX_ESRCH || windows_thread_tid(task) != posting->tid) return;
    posting->result = kernel_signal_post(posting->process, task, HOST_SIGNAL_THREAD, posting->info);
    windows_thread_interrupt(task);
}

static int64_t post(Posting posting) {
    if (posting.tid) {
        posting.result = -LINUX_ESRCH;
        windows_threads_for_each(post_to_thread, &posting);
        return posting.result;
    }
    int64_t result = kernel_signal_post(posting.process, posting.poster, HOST_SIGNAL_PROCESS, posting.info);
    windows_threads_for_each(interrupt_thread, NULL);
    return result;
}

static int64_t send_signal(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                           const LinuxSignalfdSiginfo *info) {
    KernelProcess *process = sender->process;
    if (kind == HOST_SIGNAL_THREAD) {
        if (group && group != process->pid) return post_to_mailbox(group, info);
        return post((Posting){.process = process, .tid = target, .info = info});
    }
    // There are no process groups: this process is its own.
    if (target == 0 || target == -1 || target == process->pid || target == -process->pid)
        return post((Posting){.process = process, .poster = sender, .info = info});
    return post_to_mailbox(target < 0 ? -target : target, info);
}

void windows_signal_post(const LinuxSignalfdSiginfo *info) {
    post((Posting){.process = signals.process, .info = info});
}

static const HostThread host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted};
static const HostProc host_proc = {.default_action = default_action, .send_signal = send_signal};
static const Host host = {.thread = &host_thread, .proc = &host_proc};

// ---- The mailbox --------------------------------------------------------------------------------

// Hands what other processes sent to the kernel, as signals to the process.
static DWORD WINAPI drain_mailbox(void *argument) {
    (void)argument;
    for (;;) {
        if (WaitForSingleObject(signals.arrived, INFINITE) != WAIT_OBJECT_0) return 1;
        LinuxSignalfdSiginfo info;
        while (kernel_signal_queue_take(&signals.mailbox->queue, ~UINT64_C(0), &info))
            post((Posting){.process = signals.process, .info = &info});
    }
}

int windows_signals_init(KernelProcess *process, const KernelBlockHooks *block) {
    signals.process = process;
    signals.block = *block;
    kernel_mutex_init(&signals.lock);
    kernel_cond_init(&signals.changed);
    process->host = &host;
    wchar_t mapping_name[64], event_name[64];
    mailbox_names(process->pid, mapping_name, event_name);
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(Mailbox),
                                        mapping_name);
    if (!mapping) return -1;
    signals.mailbox = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Mailbox));
    signals.arrived = CreateEventW(NULL, FALSE, FALSE, event_name);
    if (!signals.mailbox || !signals.arrived) return -1;
    kernel_signal_queue_clear(&signals.mailbox->queue);
    HANDLE thread = CreateThread(NULL, 64 * 1024, drain_mailbox, NULL, 0, NULL);
    if (!thread) return -1;
    CloseHandle(thread);
    return 0;
}
