#ifndef ELF_RUNTIME_WINDOWS_INSTANCE_H
#define ELF_RUNTIME_WINDOWS_INSTANCE_H

// A Windows worker's part in its instance (core/instance/instance.h), whatever its guest
// architecture: every worker is a process of one, which its broker made (host/win32/broker.h).
// Its process table is in a section every worker of the instance maps (host/win32/children.h), its
// broker answers on a pipe, its network traffic goes where the egress setting says
// (core/net/egress.h), and its tmpfs mounts, shared futexes and serial devices are the instance's.

#include "mounts.h"
#include "core/event/futex.h"
#include "core/instance/instance.h"
#include "core/task/sys_process.h"
#include "../../core/net/egress.h"

#include <stdint.h>

typedef struct {
    KernelLocalInstance local;
    // Where guest network traffic goes (local.instance.egress), and the settings it was read from,
    // which a fork child reads again (NULL: the default).
    KernelEgressConfig egress;
    char *egress_setting;
    char *dns_setting;
    const KernelBlockHooks *block; // what the worker's threads let go of while they wait
} WindowsInstance;

// What of a worker's process the instance's are: its process, whose memory's shared mappings are
// the instance's objects, its futexes, whose shared keys wait in the instance's table, and its
// mounts, whose tmpfs mounts and serial devices become the instance's.
typedef struct {
    KernelProcess *process;
    GuestMemory *memory;
    KernelFutexTable *futex;
    KernelFutexWords *futex_words;
    WindowsMounts *mounts;
    KernelFiles *files;
} WindowsInstanceMember;

// Reads the egress setting (NULL: directly) and the DNS rules (core/net/dns.h; NULL: the egress
// setting's default), and keeps both for a fork child. NULL, or what is wrong.
const char *windows_instance_configure(WindowsInstance *instance, const char *egress, const char *dns);

// Opens the instance whose table is in `section` and whose broker answers at `broker`, and makes
// `member` a part of it (its process not yet one of the table's: windows_instance_join). `block` is
// what the worker's threads let go of while they wait. 0, or a negative Linux errno.
int windows_instance_open(WindowsInstance *instance, void *section, const char *broker,
                          const WindowsInstanceMember *member, const KernelBlockHooks *block);

// Makes the process of `task`, whose first thread `task` is, a process of the instance: its first
// (pid 0), whose program is `program`, or fork child `pid`. Its host identity is the worker's
// Windows process id. Signals other processes send it wait in the table until it takes them
// (windows_instance_receive). 0, or a negative Linux errno.
int windows_instance_join(WindowsInstance *instance, KernelTask *task, int32_t pid, const KernelExec *program);
// The signals other processes send `process` reach it from now on through the table's doorbell
// (kernel_signal_relay), and those that came before now: once its locks, its signal state and its
// first thread are in place, since the relay posts to them at once (a fork child's parent may
// signal it, PTRACE_ATTACH among them, before the child has started).
void windows_instance_receive(WindowsInstance *instance, KernelProcess *process);

// The parent of guest process `pid` in the instance's table, 0 for one whose parent is outside it
// (what /proc and getppid show).
int32_t windows_instance_parent(WindowsInstance *instance, int32_t pid);

#endif
