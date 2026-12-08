#ifndef ELF_RUNTIME_HOST_LINUX_SIGNALS_H
#define ELF_RUNTIME_HOST_LINUX_SIGNALS_H

// The Linux host's signals for a worker (core/host.h): linux_host_system is the Host of the
// worker's processes. Host signals the guest catches are posted to the kernel (linux_signals_catch);
// the guest's dispositions route the host's (HostProc.route_signal); a guest signal one process
// sends another goes through the process table (kernel_process_signal), never as a host signal;
// a thread of the worker owns the host files the guest asked signal-driven I/O of (HostAsync).

#include "engine.h"
#include "core/fd/fd_table.h"
#include "../../core/host.h"
#include "core/instance/process_table.h"
#include "core/task/task.h"

#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <signal.h>
#include <sys/types.h>

// One guest process's part in the host's signals (linux_signals_open): its process and
// descriptors, and its watch thread, a host thread that owns the host files the guest asked
// signal-driven I/O of and takes the process's child notifications (signals.c, "Signal-driven
// I/O"). Each guest process has its own, which a host fork copies (linux_signals_forked).
typedef struct LinuxSignals {
    KernelProcess *process;
    GuestFdTable *files;
    // The watch thread's task: not one of the process's threads, but it holds the FD locks as one.
    KernelTask watch_task;
    pthread_mutex_t watch_lock;
    pid_t watch_tid; // the watch thread's host tid, 0 before it starts
    sem_t watch_started;
    // linux_signals_close: the watch thread is to end, and ended.
    _Atomic int closing;
    sem_t watch_ended;
} LinuxSignals;

// What the worker hands the host's signals: the instance's process table, the host terminal as
// the table knows it (0: the guest does not have it), its engine (set before any guest thread is
// listed or a signal posted for one), its threads' tasks, the LinuxSignals of the guest process
// whose memory `process` runs in (its own; a vfork child's parent's), and those of the guest
// process the host process's own signals are for, which no guest thread takes.
typedef struct {
    KernelProcessTable *processes;
    const uint32_t *host_terminal;
    const LinuxEngine *const *engine;
    KernelTask *(*task)(LinuxGuestThread *thread);
    LinuxGuestThread *(*thread)(KernelTask *task);
    LinuxSignals *(*signals)(const KernelProcess *process);
    LinuxSignals *own;
    void (*receive_child_signals)(LinuxSignals *signals); // with the worker's signal locks held
    // A host process that runs several guest processes (refactor/22-single-process.md, section 15;
    // core/task/process_set.h), or NULL: the host catches every signal, its terminal's go to each
    // process of the set, and what comes from outside the instance to `own`'s process, the root.
    struct KernelProcessSet *set;
    // HostProc.end_alone, with `set`.
    int (*end_alone)(KernelProcess *process, int signal);
} LinuxSignalsHost;

// The Host of the worker's processes: the Linux host's threads, processes and signal-driven I/O,
// with the worker's memory and task tables and the descriptors' events (core/host.h). The worker's
// tables are the same for each of its processes.
const Host *linux_host_system(const HostMem *mem, const HostTask *task, const GuestFdEventOps *events);

// Before any signal is routed or caught; `host` stays the worker's. A signal handler takes no
// context: the host's signals reach the guest through it.
void linux_signals_init(const LinuxSignalsHost *host);
// `signals` is guest process `process`'s, with descriptors `files`; its watch thread starts when
// first needed.
void linux_signals_open(LinuxSignals *signals, KernelProcess *process, GuestFdTable *files);
// The guest starts with the host's ignored signals ignored, as a program execve starts does, and
// the host with the guest's dispositions.
void linux_signals_inherit(KernelProcess *process);
// The host's handler of the signals the guest catches, and of kicks (LinuxEngineConfig.sent_signal).
void linux_signals_catch(int signal, siginfo_t *info, void *context);
// Ends the process as Linux does when execve fails after the old program is gone.
_Noreturn void linux_signals_die(int signal);

// Stops this host process as the host stops a job (SIGTSTP at its default action), and returns once
// it is continued: what the caller's shell sees when guest pid 1 stops on the terminal and the
// broker is a thread of this host process (host/linux/broker.h). The calling thread blocks every
// signal; it alone takes this one.
void linux_signals_stop_host(void);
// In a fork child, for its copy of `signals`: the watch thread did not survive the fork.
void linux_signals_forked(LinuxSignals *signals);
// The guest process of `signals` ended while its host process goes on: its watch thread ends, and
// `signals` holds nothing more.
void linux_signals_close(LinuxSignals *signals);
// Binds the instance's child notifications of `process` to the watch thread of the guest process
// it runs in.
int linux_signals_watch_children(KernelProcess *process);

#endif
