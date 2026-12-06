#ifndef ELF_RUNTIME_HOST_LINUX_SIGNALS_H
#define ELF_RUNTIME_HOST_LINUX_SIGNALS_H

// The Linux host's signals for a worker (core/host.h): linux_host_system is the Host of the
// worker's process. Host signals the guest catches are posted to the kernel (linux_signals_catch);
// the guest's dispositions route the host's (HostProc.route_signal); a guest signal one worker
// sends another goes as the host's rt_sigqueueinfo with the guest's siginfo (linux_signals_queue);
// a thread of the worker owns the host files the guest asked signal-driven I/O of (HostAsync).

#include "engine.h"
#include "core/fd/fd_table.h"
#include "../../core/host.h"
#include "core/instance/process_table.h"
#include "core/task/task.h"

#include <signal.h>
#include <sys/types.h>

// What the worker hands the host's signals: its process, descriptors, the instance's process table,
// the host terminal as the table knows it (0: the guest does not have it), its engine (set before
// any guest thread is listed or a signal posted for one), and its threads' tasks.
typedef struct {
    KernelProcess *process;
    GuestFdTable *files;
    KernelProcessTable *processes;
    const uint32_t *host_terminal;
    const LinuxEngine *const *engine;
    KernelTask *(*task)(LinuxGuestThread *thread);
    LinuxGuestThread *(*thread)(KernelTask *task);
    void (*receive_child_signals)(void); // with the worker's signal locks held
} LinuxSignalsHost;

extern const Host linux_host_system;

// Before any signal is routed or caught; `host` stays the worker's.
void linux_signals_init(const LinuxSignalsHost *host);
// The guest starts with the host's ignored signals ignored, as a program execve starts does, and
// the host with the guest's dispositions.
void linux_signals_inherit(KernelProcess *process);
// The host's handler of the signals the guest catches, and of kicks (LinuxEngineConfig.sent_signal).
void linux_signals_catch(int signal, siginfo_t *info, void *context);
// Queues the guest's signal `info` for host process `target`, or for its thread `target` of
// process `group`. Returns the host call's result (-1 with errno).
long linux_signals_queue(HostSignalTarget kind, pid_t target, pid_t group, const LinuxSignalfdSiginfo *info);
// Ends the process as Linux does when execve fails after the old program is gone.
_Noreturn void linux_signals_die(int signal);
// In a fork child: the watch thread of signal-driven I/O did not survive the fork.
void linux_signals_forked(void);
// Binds the instance's child notifications to this worker's signal watch.
int linux_signals_watch_children(KernelProcess *process);
// Imports an already pending child notification while the worker's signal locks are held.
void linux_signals_receive_child(KernelProcess *process, KernelTask *fallback);

#endif
