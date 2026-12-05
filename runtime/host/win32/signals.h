#ifndef ELF_RUNTIME_WINDOWS_SIGNALS_H
#define ELF_RUNTIME_WINDOWS_SIGNALS_H

// Signals on Windows: the host primitives of core/host.h for the Windows workers.
//
// Windows has no signals of its own, so every signal a guest gets was sent by a guest: by itself
// (kernel_signal_post, directly), or by another guest process through this process's mailbox, a
// named shared KernelSignalQueue that a thread of the worker drains into the kernel. They are
// delivered when a system call ends (kernel_syscall_exit), or at a safe point of the engine: a
// thread blocked in a call is woken and one running guest code is kicked (windows_thread_interrupt). A default action that ends the process
// ends it with an exit status that says which signal it was (windows_signal_exit_code).

#include "core/task/task.h"
#include "core/event/waiter.h"

struct KernelHandoff;

// Gives `process` the Windows host (process->host) and opens its mailbox, named after the
// worker's Windows process id. With the instance's process table (host/win32/children.h), kill and
// its kin come here with host identities: Windows process ids, and guest tids for threads.
// Signals sent to a thread find it in the registry (host/win32/threads.h); `block` releases and
// retakes what the worker holds during a system call, around a wait for signals. 0, or -1 when
// the mailbox cannot be made. `start_exec` is HostProc.start_exec, the worker's clean workers
// (core/task/exec_record.h), or NULL for a worker without fork.
int windows_signals_init(KernelProcess *process, const KernelBlockHooks *block,
                         int64_t (*start_exec)(KernelTask *task, int32_t pid, const struct KernelHandoff *record));

// A vfork child (core/task/vfork.h) runs on the calling thread, registered as `thread`
// (host/win32/threads.h), from windows_signals_vfork_begin to windows_signals_vfork_end: what this
// process gets for it locally (HOST_SIGNAL_VFORK, HOST_SIGNAL_VFORK_THREAD) the child the thread
// runs takes, and what other processes send it comes to a mailbox of the thread's own, named after
// the worker and the thread, which the mailbox's thread drains too. A signal for a vfork child
// that finds the thread back as this process's is dropped. Called outside the thread registry's
// lock; begin returns 0 or -ENOMEM. Nested vforks on one thread share its mailbox.
int windows_signals_vfork_begin(uint32_t thread);
void windows_signals_vfork_end(uint32_t thread);

// Hands the kernel, from the calling thread, what other processes sent this one and the mailbox
// still holds, as the mailbox's thread would: once it returns, every signal sent to this process
// before the call is pending in it. Nothing without a mailbox (the broker).
void windows_signals_receive(void);

// The names of what the instance's processes share by name (the mailboxes here, the process
// table's events, host/win32/children.h): NAME in the namespace the prefix begins. A worker's is
// "Local\", which Windows puts in the namespace of the worker's AppContainer; the broker, which
// runs outside it (host/win32/broker.h), sets that AppContainer's own before it makes any name.
enum { WINDOWS_OBJECT_NAME_CHARS = 256 };
void windows_objects_set_namespace(const wchar_t *prefix);
// Writes the name `format` makes, in the namespace, into `name`.
void windows_object_name(wchar_t name[WINDOWS_OBJECT_NAME_CHARS], const wchar_t *format, ...);

// Posts a process-directed signal from any host thread: to this process, or to the mailbox of the
// worker with Windows process id `host`. 0 or a negative Linux errno.
void windows_signal_post(const LinuxSignalfdSiginfo *info);
int64_t windows_signal_post_to(int64_t host, const LinuxSignalfdSiginfo *info);
struct KernelSignalTarget;
// Queues a kernel-generated signal without running its receiver inline in the caller.
int64_t windows_signal_post_resolved(const struct KernelSignalTarget *target, int to_thread,
                                     const LinuxSignalfdSiginfo *info);

// The exit status of a process a signal ended, which no exit status a guest chooses (0..255) is,
// and back: the signal, or 0 for an ordinary exit.
enum { WINDOWS_SIGNAL_EXIT = 0x4c000000 };
static inline unsigned windows_signal_exit_code(int signal) { return WINDOWS_SIGNAL_EXIT | (unsigned)signal; }
static inline int windows_exit_signal(unsigned code) {
    return (code & ~0x7fu) == WINDOWS_SIGNAL_EXIT ? (int)(code & 0x7f) : 0;
}

#endif
