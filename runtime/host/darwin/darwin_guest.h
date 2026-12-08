#ifndef ELF_RUNTIME_DARWIN_GUEST_H
#define ELF_RUNTIME_DARWIN_GUEST_H

#include <pthread.h>
#include <stdatomic.h>
#include "../../core/guest.h"
#include "core/task/inprocess.h"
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
// The engine that runs the process's guest code (fixed_native.c for AArch64 guests, x86_engine.c for
// x86-64 ones): the guest's architecture, and what the process asks of the engine.
typedef struct {
    GuestMachine machine;
    const struct GuestAbi *abi;
    // NULL, or why the engine cannot load `program`, prepared (core/task/program.h): execve fails
    // with ENOEXEC before anything changes.
    const char *(*check)(const KernelProgram *program);
    // execve's (core/task/execve.h, KernelExecHost): optional `build` makes what can fail of the
    // new program's image beside the old one, once the process's other threads are gone (0, or a
    // negative Linux errno with nothing changed); `replace`, past the point of no return, puts it in
    // the old one's place, and the calling thread starts it as the call returns (0, or a negative
    // errno: the process ends with SIGSEGV). The caller keeps `program`.
    int (*build)(KernelProgram *program);
    int (*replace)(KernelProgram *program);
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

// The guest process this worker was started for (core/task/task.h), set up by darwin_guest_init: its descriptors
// start with the worker's standard streams, and its files are on the mount table (darwin_file.h,
// proxy_fs.h), whose host directories the launcher on `broker` holds (-1: the guest has none). Its
// memory is `memory`, in `space` when window_memory.h keeps it (NULL: the engine keeps it itself, in
// the host's own memory).
KernelProcess *darwin_guest_process(void);
// What the calls of `process`'s threads use (a vfork child's are core's: kernel_vfork_host): the
// GuestHost and the sockets over its descriptors and file state.
const GuestHost *darwin_guest_host_of(const KernelProcess *process);
const struct GuestSockets *darwin_guest_sockets_of(const KernelProcess *process);

// Several guest processes in this host process (refactor/22-single-process.md, section 15). From
// darwin_guest_set_inprocess on (once, before the root's first program runs, with `inprocess` set up
// with the root, kernel_inprocess_init), a fork makes the child in this host process
// (kernel_inprocess_fork) and a vfork child's execve starts its program in a new one
// (kernel_inprocess_exec); the host's signals are caught whatever the root's dispositions, and what
// came from outside the instance is the root's; the doorbell's relay hands each process its own
// (kernel_process_set_relay); and a guest process other than the root ends alone
// (HostProc.end_alone). The worker's KernelInprocessOps make and let go of a process with these:
// - darwin_guest_process_new: a process for `creator`'s fork or execve, with memory `memory` (in
//   `space`, NULL when window_memory.h does not keep it): zeroed but for its KernelProcess's memory,
//   locks (the host process's lock) and instance, and the creator's resource limits; its descriptor
//   table and file state for core to fill (*files, *kernel_files); its relay started. 0 or a
//   negative Linux errno.
// - darwin_guest_process_forked: what a fork child keeps of its parent beside its memory (the break).
// - darwin_guest_process_free: the relay ends, and the process goes, but while a signalfd names it.
// All with the process lock held.
void darwin_guest_set_inprocess(KernelInprocess *inprocess);
int darwin_guest_process_new(const KernelProcess *creator, GuestMemory *memory, DarwinGuestSpace *space,
                             KernelProcess **out, GuestFdTable **files, KernelFiles **kernel_files);
void darwin_guest_process_forked(KernelProcess *child, const KernelProcess *parent);
void darwin_guest_process_free(KernelProcess *process);
// A new thread's tid in `task`'s process, from the instance's table, with the credentials of `task`.
int32_t darwin_guest_thread_id(const KernelTask *task);
int darwin_guest_init(GuestMemory *memory, DarwinGuestSpace *space, int broker, const DarwinGuestEngine *engine,
                      pthread_mutex_t *process_lock, int restoring);
// What the worker was started with, from its RunSpec: the guest's standard streams (host
// descriptors; -1: closed), which are the worker's own 0, 1 and 2 in macOS's and not in iOS's,
// whose worker is a library in another program's process; its egress setting and DNS rules
// (core/net/egress.h; NULL: direct, and the setting's default); and the mounts a restore takes
// whatever its snapshot recorded (--remap: KernelSnapshotRestore.remap; NULL: none). Set once,
// before darwin_guest_init; `settings` must stay valid. Without it, the streams are 0, 1 and 2,
// the egress is direct and nothing is remapped.
typedef struct {
    int streams[3];
    const char *egress, *dns;
    const char *remap;
} DarwinGuestSettings;
void darwin_guest_set_settings(const DarwinGuestSettings *settings);
// The guest's terminal sent `signal` (a Linux signal: SIGWINCH as its size changed, SIGINT for a
// typed ^C), as a host terminal does: posted to every guest process of this host process
// (kernel_signal_from_terminal, without a terminal to test the foreground group by). From any
// thread, and from a signal handler.
void darwin_guest_terminal_signal(int signal);
// The process can be snapshotted (its instance has a name: process.h, WORKER_CONTROL_FD) or was
// restored from one: it keeps to what a snapshot can record (its standard streams as files a
// snapshot records, a named CPU baseline), whichever memory it is in (window_memory.h). It may fork;
// a snapshot is refused while the instance has another process (core/snapshot/snapshot.h). Set
// once, before darwin_guest_init.
void darwin_guest_set_checkpointable(void);
int darwin_guest_checkpointable(void);
void darwin_guest_checkpoint_save(KernelSnapshotSave *save);
void darwin_guest_checkpoint_restore(KernelSnapshotRestore *restore);
int darwin_guest_checkpoint_restored(void);
void darwin_guest_checkpoint_rejected(void);

// What the engine that runs the process's guest code gives a snapshot of it: what it keeps of a
// thread outside its KernelTask (KernelSnapshotSave.thread_state; `host` is `context`), the
// process's memory as core sees it, its heap (brk: NULL where darwin_guest.c keeps it, as for the
// AArch64 engine), and the CPU the guest is shown and the instruction set it is held to, which stay
// where they are while the process runs.
typedef struct {
    void (*thread_state)(void *context, KernelTask *task, uint64_t *tls, uint64_t *clear_child_tid);
    MmSpace (*memory)(void *context);
    void (*heap)(void *context, uint64_t *start, uint64_t *brk);
    const GuestCpuModel *cpu;
    const GuestIsaPolicy *isa;
    void *context;
} DarwinSnapshotEngine;
// Answers, on a host thread of its own, the commands the supervisor hands over `control` (the
// worker's WORKER_CONTROL_FD, process.h; core/instance/control.h): snapshot and snapshot-exit, of
// the process `engine` runs, through core/snapshot; the client publishes the snapshot, and
// snapshot-exit then ends the process with status 0. `engine` must stay valid. 0, or an errno
// when the thread cannot start.
int darwin_guest_serve_control(int control, const DarwinSnapshotEngine *engine);
// The process's first program, prepared (core/task/program.h): argv[0] through the mount table.
// Returns 0 or a negative Linux errno; the caller releases `program` either way.
int darwin_guest_first_program(size_t argc, char *const argv[], size_t envc, char *const envp[],
                               KernelProgram *program);
// Makes the program that now runs what /proc/self shows.
void darwin_guest_show_program(const KernelProgram *program);
// The engine that runs guest code from now on (at start, or execve into another); `engine` must
// stay valid.
void darwin_guest_set_signal_engine(const DarwinSignalEngine *engine);

// `thread` (its task and tid set) is one of its process's, run by host thread `host`, from now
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
// The live thread with guest tid `tid` of the calling process, or NULL. With the process lock held.
DarwinGuestThread *darwin_guest_thread_find(int32_t tid);
// Makes `thread` look at its signals soon: a host call it waits in fails with EINTR, and guest
// code it runs stops where the engine can stop it (DarwinSignalEngine.interrupt).
void darwin_guest_kick(DarwinGuestThread *thread);

void darwin_guest_image(uint64_t base, size_t size, uint64_t brk);
void darwin_guest_on_exit(int status);
// A signal's number on the other system, or 0 where it has none.
int darwin_linux_to_darwin_sig(int lsig);
int darwin_darwin_to_linux_sig(int dsig);
// The host descriptor of guest descriptor `fd` when the guest may map it (darwin_file_mappable),
// else -1.
int darwin_guest_file(int fd);
int darwin_linux_errno(int error);

#endif
