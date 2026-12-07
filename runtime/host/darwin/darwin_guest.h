#ifndef ELF_RUNTIME_DARWIN_GUEST_H
#define ELF_RUNTIME_DARWIN_GUEST_H

#include <pthread.h>
#include <stdatomic.h>
#include "../../core/guest.h"
#include "core/task/program.h"
#include "core/task/task.h"
#include "core/snapshot/snapshot.h"
#include "window_memory.h"

extern GuestHost darwin_guest_host;
// The process's children as the instance's table sees them (darwin_guest.c, "Host children"):
// what the relay does at each service, with the process lock taken; and the table host's
// collect, wait and receive (core/instance/process_table.h, KernelProcessTableHost), under it.
void darwin_guest_service_children(void);
void darwin_guest_collect_children(void);
int darwin_guest_wait_children(KernelTask *waiter, _Atomic uint32_t *events, uint32_t seen);
void darwin_guest_receive_child_signals(void);
void darwin_guest_after_fork_ready(void);
int64_t darwin_inline_child_operation(KernelTask *caller, GuestOperation op, const uint64_t args[6]);
const struct GuestSockets *darwin_guest_sockets(void);
// The engine that runs the process's guest code (fixed_native.c for AArch64 guests, x86_engine.c for
// x86-64 ones): the guest's architecture, and what the process asks of the engine.
typedef struct {
    GuestMachine machine;
    const struct GuestAbi *abi;
    // NULL, or why the engine cannot load `program`, prepared (core/task/program.h): execve fails
    // with ENOEXEC before anything changes.
    const char *(*check)(const KernelProgram *program);
    // Replaces the running program with `program`; returns 0, or a negative Linux errno while the
    // old program is still there. The caller keeps `program`.
    int (*exec)(KernelProgram *program);
    // In a fork child that goes on running the parent's program (an inline vfork's execve): the
    // engine's state, of which only the calling thread's is left.
    void (*forked)(void);
    // Around every host fork (optional): the engine makes its state one a fork can copy, and lets
    // go of it after, in both processes (`child` nonzero in the new one, whose only thread the
    // calling one is).
    void (*before_fork)(void);
    void (*after_fork)(int child);
} DarwinGuestEngine;

// A guest thread of this process, which an engine embeds in its own thread object: signals sent
// to the thread find it by its tid (tkill), and the worker wakes it for the signals it can take.
// The process lock guards the list of them.
typedef struct DarwinGuestThread {
    KernelTask task;
    int32_t tid;
    pthread_t host;
    _Atomic int kicked; // the next SIGURG this thread gets is the worker's (darwin_guest_kick)
    struct DarwinGuestThread *next;
} DarwinGuestThread;

// What the engine running guest code does about host signals (darwin_guest_set_signal_engine).
typedef struct {
    // Darwin signals (bit 1 << (number - 1)) the engine handles itself, which the guest's
    // dispositions leave alone. SIGSEGV, SIGBUS, SIGILL and SIGTRAP are always the engine's.
    uint32_t host_signals;
    // Called in a host signal handler once a signal for the guest was posted, or a kick arrived,
    // on a thread that runs guest code: may steer it (context: its ucontext_t) to
    // kernel_signal_deliver. NULL: the thread takes its signals at its next system call.
    void (*interrupt)(void *context);
} DarwinSignalEngine;

// The guest process this worker runs (core/task/task.h), set up by darwin_guest_init: its descriptors
// start with the worker's standard streams, and its files are on the mount table (darwin_file.h,
// proxy_fs.h), whose host directories the launcher on `broker` holds (-1: the guest has none). Its
// memory is `memory`, in `space` when window_memory.h keeps it (NULL: the engine keeps it itself, in
// the host's own memory).
KernelProcess *darwin_guest_process(void);
// A new thread's tid, from the instance's table, with the credentials of `task`.
int32_t darwin_guest_thread_id(const KernelTask *task);
int darwin_guest_init(GuestMemory *memory, DarwinGuestSpace *space, int broker, const DarwinGuestEngine *engine,
                      pthread_mutex_t *process_lock, int restoring);
// The worker has a checkpoint channel (process.h, WORKER_CHECKPOINT_FD): the process keeps to what a
// snapshot can hold (no fork, its standard streams as files a snapshot records, a named CPU
// baseline), whichever memory it is in (window_memory.h). Set once, before darwin_guest_init.
void darwin_guest_set_checkpointable(void);
int darwin_guest_checkpointable(void);
void darwin_guest_checkpoint_save(KernelSnapshotSave *save);
void darwin_guest_checkpoint_restore(KernelSnapshotRestore *restore);
int darwin_guest_checkpoint_restored(void);
void darwin_guest_checkpoint_rejected(void);
// The process's first program, prepared (core/task/program.h): argv[0] through the mount table.
// Returns 0 or a negative Linux errno; the caller releases `program` either way.
int darwin_guest_first_program(size_t argc, char *const argv[], size_t envc, char *const envp[],
                               KernelProgram *program);
// Makes the program that now runs what /proc/self shows.
void darwin_guest_show_program(const KernelProgram *program);
// The engine that runs guest code from now on (at start, or execve into another); `engine` must
// stay valid.
void darwin_guest_set_signal_engine(const DarwinSignalEngine *engine);

// `thread` (its task and tid set) is one of the process's, run by host thread `host`, from now
// until it is detached. Both with the process lock held.
void darwin_guest_thread_attach(DarwinGuestThread *thread, pthread_t host);
void darwin_guest_thread_detach(DarwinGuestThread *thread);
// pthread_create for the worker: the new thread starts with every host signal blocked, until it
// enters the guest thread it runs.
int darwin_guest_create_host_thread(pthread_t *thread, void *(*start)(void *), void *argument);
// The calling host thread runs `thread` from now on, and takes host signals.
void darwin_guest_thread_enter(DarwinGuestThread *thread);
// The guest thread the calling host thread runs, or NULL.
DarwinGuestThread *darwin_guest_thread_current(void);
// The live thread with guest tid `tid`, or NULL. With the process lock held.
DarwinGuestThread *darwin_guest_thread_find(int32_t tid);
// Makes `thread` look at its signals soon: a host call it waits in fails with EINTR, and guest
// code it runs stops where the engine can stop it (DarwinSignalEngine.interrupt).
void darwin_guest_kick(DarwinGuestThread *thread);

void darwin_guest_image(uint64_t base, size_t size, uint64_t brk);
// execve replaced the program with `program` (core/task/sys_process.h, kernel_process_exec).
void darwin_guest_on_exec(const KernelExec *program);
void darwin_guest_on_exit(int status);
// A signal's number on the other system, or 0 where it has none.
int darwin_linux_to_darwin_sig(int lsig);
int darwin_darwin_to_linux_sig(int dsig);
// The host descriptor of guest descriptor `fd` when the guest may map it (darwin_file_mappable),
// else -1.
int darwin_guest_file(int fd);
int darwin_linux_errno(int error);

#endif
