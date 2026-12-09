#ifndef ELF_RUNTIME_WINDOWS_SIGNALS_H
#define ELF_RUNTIME_WINDOWS_SIGNALS_H

// Signals on Windows: the host primitives of core/host.h for the Windows workers.
//
// Windows has no signals of its own, so every signal a guest gets was sent by a guest: by itself
// (kernel_signal_post, directly), or by another guest process through the instance's process
// table, whose doorbell wakes this worker's relay thread (kernel_signal_relay). They are delivered
// when a system call ends (kernel_syscall_exit), or at a safe point of the engine: a thread
// blocked in a call is woken and one running guest code is kicked (windows_thread_interrupt). A
// default action that ends the process ends it with an exit status that says which signal it was
// (windows_signal_exit_code).

#include "core/task/task.h"
#include "core/event/waiter.h"

struct KernelHandoff;

// The Windows host's tables (core/host.h), which the worker's Host takes.
extern const HostThread windows_host_thread;
extern HostProc windows_host_proc;

// Sets the host's signals up. `block` releases and retakes what the worker holds during a system
// call, around a wait for signals. 0. `start_exec` is HostProc.start_exec, the worker's clean
// workers (core/task/exec_record.h), or NULL for a worker without fork.
int windows_signals_init(const KernelBlockHooks *block,
                         int64_t (*start_exec)(KernelTask *task, int32_t pid, const struct KernelHandoff *record,
                                              struct KernelExecStart *start));

// HostProc.end_alone, for a host process that runs several guest processes
// (refactor/22-single-process.md, section 15): `end_alone` says whether a default action that ends
// `process` ends it alone, and ends it so. Every guest process of the worker has the same host.
void windows_signals_set_end_alone(int (*end_alone)(KernelProcess *process, int signal));

// The names of what the instance's processes share by name (the process table's events,
// host/win32/children.h): NAME in the namespace the prefix begins. A worker's is
// "Local\", which Windows puts in the namespace of the worker's AppContainer; the broker, which
// runs outside it (host/win32/broker.h), sets that AppContainer's own before it makes any name.
enum { WINDOWS_OBJECT_NAME_CHARS = 256 };
void windows_objects_set_namespace(const wchar_t *prefix);
// Writes the name `format` makes, in the namespace, into `name`.
void windows_object_name(wchar_t name[WINDOWS_OBJECT_NAME_CHARS], const wchar_t *format, ...);

// The exit status of a process a signal ended, which no exit status a guest chooses (0..255) is,
// and back: the signal, or 0 for an ordinary exit.
enum { WINDOWS_SIGNAL_EXIT = 0x4c000000 };
static inline unsigned windows_signal_exit_code(int signal) { return WINDOWS_SIGNAL_EXIT | (unsigned)signal; }
static inline int windows_exit_signal(unsigned code) {
    return (code & ~0x7fu) == WINDOWS_SIGNAL_EXIT ? (int)(code & 0x7f) : 0;
}
// The Linux wait status of a worker that ended with exit code `code`: the signal that ended it, or
// the status its guest exited with (which a worker's exit code is, kept to eight bits).
static inline int windows_wait_status(unsigned code) {
    int signal = windows_exit_signal(code);
    return signal ? signal : (int)((code & 0xff) << 8);
}

#endif
