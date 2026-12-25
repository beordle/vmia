#ifndef ELF_RUNTIME_DARWIN_GUEST_H
#define ELF_RUNTIME_DARWIN_GUEST_H

#include <pthread.h>
#include <stdatomic.h>
#include "../../core/guest.h"
#include "core/task/inprocess.h"
#include "personality/darwin/state.h"
#include "core/task/program.h"
#include "core/task/task.h"
#include "core/event/futex.h"
#include "core/snapshot/snapshot.h"
#include "window_memory.h"

int64_t darwin_guest_spawn(KernelTask *caller, const DarwinSpawnRequest *request);
void darwin_guest_unlock_for_wait(void);
void darwin_guest_lock_after_wait(void);
void darwin_guest_child_notice(void *context, const KernelPidNotice *notice);
// The process's children as the instance's table sees them (darwin_guest.c, "Host children"):
// what the relay does at each service, which takes what it needs; and the table host's collect,
// wait and receive (core/instance/process_table.h, KernelProcessTableHost), in a wait's call
// (receive takes the process's SIGNAL locks, to the end of the call).
// Returns the next deferred scan in milliseconds, or -1 when none is pending.
int darwin_guest_service_children(void);
void darwin_guest_quiesce_relays(int enable);
void darwin_guest_collect_children(void);
int darwin_guest_wait_children(KernelTask *waiter, _Atomic uint32_t *events, uint32_t seen);
void darwin_guest_receive_child_signals(void);
void darwin_guest_after_fork_ready(void);
typedef void (*DarwinMappedFileHook)(const GuestMemory *memory, uint64_t start, uint64_t size, uint64_t offset, int fd);
void darwin_guest_set_mapped_file_hook(DarwinMappedFileHook hook);
void darwin_guest_notify_mapped_file(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t offset, int fd);
// The engine that runs the process's guest code (fixed_native.c for AArch64 guests, x86_engine.c for
// x86-64 ones): the guest's architecture, and what the process asks of the engine.
typedef struct {
    GuestMachine machine;
    // The 32-bit ABI whose programs it runs too (KernelProcess.compat), or 0.
    GuestMachine compat32;
    const struct GuestAbi *abi;
    // NULL, or why the engine cannot load `program`, prepared (core/task/program.h): execve fails
    // with ENOEXEC before anything changes.
    const char *(*check)(const KernelProgram *program);
    // execve's (core/task/execve.h, KernelExecHost): optional `build` makes what can fail of the
    // new program's image beside the old one, once the process's other threads are gone (0, or a
    // negative Linux errno with nothing changed); `replace`, past the point of no return, puts it in
    // the old one's place, and the calling thread's call ends in the new program's registers (0, or
    // a negative errno: the process ends with SIGSEGV). The caller keeps `program`.
    int (*build)(KernelProgram *program);
    int (*replace)(KernelProgram *program);
    // Optional: replaces the running program for Darwin posix_spawn(POSIX_SPAWN_SETEXEC).
    int (*exec_spawn)(KernelProgram *program, const DarwinSpawnRequest *set_exec);
    // In a fork child that goes on running the parent's program (an inline vfork's execve): the
    // engine's state, of which only the calling thread's is left.
    void (*forked)(void);
    // Around every host fork (optional): the engine makes its state one a fork can copy, and lets
    // go of it after, in both processes (`child` nonzero in the new one, whose only thread the
    // calling one is).
    void (*before_fork)(void);
    void (*after_fork)(int child);
    // The engine's memory and task tables of the process's Host (core/host.h), NULL for this
    // worker's own (darwin_guest_mem, darwin_guest_task), whose members an engine's may take.
    const HostMem *mem;
    const HostTask *task;
} DarwinGuestEngine;

// The worker's memory and task tables (core/host.h): memory in window_memory.h's space or the
// host's own, a fork, execve, futex, limits and usage of the process; what an engine's tables take.
extern const HostMem darwin_guest_mem;
extern const HostTask darwin_guest_task;
int64_t darwin_guest_memfd_create(KernelTask *task, uint64_t name, uint64_t flags);
int64_t darwin_guest_map_file(KernelTask *task, const GuestFdResource *file, const uint64_t args[6]);
int64_t darwin_guest_fork(KernelTask *task, const uint64_t args[6]);
int64_t darwin_guest_execve(KernelTask *task, const uint64_t args[6]);
int64_t darwin_guest_futex(KernelTask *task, const uint64_t args[6]);
KernelFutexTable *darwin_guest_futex_table(KernelProcess *process);
int64_t darwin_guest_prlimit(KernelTask *task, const uint64_t args[6]);
int darwin_guest_usage(KernelTask *task, int who, KernelRusage *out);

// A guest thread of this process, which an engine embeds in its own thread object: signals sent
// to the thread find it by its tid (tkill), and the worker wakes it for the signals it can take.
// The list of them is under the SIGNAL class's locks and darwin_guest.c's threads_lock.
typedef struct DarwinGuestThread {
    KernelTask task;
    int32_t tid;
    pthread_t host;
    _Atomic int kicked; // the next SIGURG this thread gets is the worker's (darwin_guest_kick)
    struct DarwinGuestThread *next;
    void *engine_state; // the thread's in an engine whose own threads do not hold this one, or NULL
} DarwinGuestThread;

// What the engine running guest code does about host signals (darwin_guest_set_signal_engine).
typedef struct {
    // Darwin signals (bit 1 << (number - 1)) the engine handles itself, which the guest's
    // dispositions leave alone. SIGSEGV, SIGBUS, SIGILL and SIGTRAP are always the engine's.
    uint32_t host_signals;
    // Called in a host signal handler once a signal for the guest was posted, or a kick arrived,
    // on a thread that runs guest code: may steer it (context: its ucontext_t) to
    // kernel_signal_deliver.
    void (*interrupt)(void *context);
    // A scheduled engine can wake the guest without sending SIGURG to a host thread.
    // This can be called from a host signal handler and must be async-signal-safe.
    void (*kick)(DarwinGuestThread *thread);
} DarwinSignalEngine;

// The guest process this worker was started for (core/task/task.h), set up by darwin_guest_init: its descriptors
// start with the worker's standard streams, and its files are on the mount table (darwin_file.h,
// proxy_fs.h), whose host directories the launcher on `broker` holds (-1: the guest has none). Its
// memory is `memory`, in `space` when window_memory.h keeps it (NULL: the engine keeps it itself, in
// the host's own memory).
KernelProcess *darwin_guest_process(void);
// The CPU the guest is shown (abi/cpu_model.h), for /proc/cpuinfo's vendor_id, family, model and
// stepping; it must live as long as the guest.
void darwin_guest_show_cpu(const GuestCpuModel *model);
const GuestCpuModel *darwin_guest_cpu(void);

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
//   locks (core's) and instance, and the creator's resource limits; its descriptor
//   table and file state for core to fill (*files, *kernel_files); its relay started. 0 or a
//   negative Linux errno.
// - darwin_guest_process_forked: what a fork child keeps of its parent beside its memory (the break).
// - darwin_guest_process_free: the relay ends, and the process goes, but while a signalfd names it.
// Called as core's inprocess machinery calls the ops (core/task/inprocess.h), with what it holds.
void darwin_guest_set_inprocess(KernelInprocess *inprocess);
int darwin_guest_process_new(const KernelProcess *creator, GuestMemory *memory, DarwinGuestSpace *space,
                             KernelProcess **out, GuestFdTable **files, KernelFiles **kernel_files);
void darwin_guest_process_forked(KernelProcess *child, const KernelProcess *parent);
void darwin_guest_process_free(KernelProcess *process);
// A new thread's tid in `task`'s process, from the instance's table, with the credentials of `task`.
int32_t darwin_guest_thread_id(const KernelTask *task);
// The root's locks are core's: the dispatcher takes what each system call needs,
// and a sleep in the host lets go of it (kernel_block_begin). The engine's own lock is the engine's;
// darwin_guest.c never takes it, and the engine takes it after any of core's (refactor/06-hosts.md,
// "Darwin 的锁").
typedef int (*DarwinWasm32Runner)(KernelTask *task, const uint8_t *raw_wasm, size_t raw_size,
                                  const char *prog_path, size_t argc, char *const argv[],
                                  size_t envc, char *const envp[],
                                  int enable_asyncify, const char *snap_out_path,
                                  uint64_t snap_after_writes, char *err_buf, size_t err_cap);
void darwin_guest_set_wasm32_runner(DarwinWasm32Runner runner);

int darwin_guest_init(GuestMemory *memory, DarwinGuestSpace *space, int broker, const DarwinGuestEngine *engine,
                      int restoring);
// What darwin_guest_init starts the guest with: its standard streams (host descriptors; -1:
// closed), which without settings are the worker's own 0, 1 and 2; its egress setting and DNS rules
// (core/net/egress.h; NULL: direct, and the setting's default); and the ports the instance
// publishes (-p, kernel_loopback_parse_publish), which only its first process has. The worker's
// start record says them (worker_start.h), or the iOS shell's RunSpec. Set once, before
// darwin_guest_init; `settings` must stay valid.
typedef struct {
    int streams[3];
    const char *egress, *dns, *remap;
    const char *root_url; // optional http(s):// URL for a remote ELFROOT3 rootfs pack
    const char *const *publish;
    size_t publish_count;
    int gui_host;
    const DarwinHost *mach; // NULL for ELF-only workers.
    struct InstanceJobs *local_jobs; // only for the embedded service, never received over IPC
} DarwinGuestSettings;
const DarwinHost *darwin_guest_mach_host(void);
struct InstanceJobs *darwin_guest_local_jobs(void);
// Once the embedded root has joined, quiesce observers before releasing
// the guest address space, then detach before destroying the service.
void darwin_guest_stop_relays(void);
void darwin_guest_detach_local(void);
void darwin_guest_set_settings(DarwinGuestSettings *settings);
int darwin_guest_host_display(void);
void darwin_guest_apply_dock_icon(void);
int32_t darwin_guest_display_session(void);
// The guest's terminal sent `signal` (a Linux signal: SIGWINCH as its size changed, SIGINT for a
// typed ^C), as a host terminal does: posted to every guest process of this host process
// (kernel_signal_from_terminal, without a terminal to test the foreground group by). From any
// thread, and from a signal handler.
void darwin_guest_terminal_signal(int signal);
// A snapshot of the process (fixed_native.c), in whichever memory it is (window_memory.h) but the
// host's own: what this part of the worker records and restores.
void darwin_guest_checkpoint_save(KernelSnapshotSave *save);
void darwin_guest_checkpoint_save_process(KernelProcess *process, KernelSnapshotSave *save);
void darwin_guest_checkpoint_restore(KernelSnapshotRestore *restore);
int darwin_guest_checkpoint_restored(void);
void darwin_guest_checkpoint_rejected(void);
// The process's first program, prepared (core/task/program.h): argv[0] through the mount table.
// Returns 0 or a negative Linux errno; the caller releases `program` either way.
int darwin_guest_first_program(size_t argc, char *const argv[], size_t envc, char *const envp[],
                               KernelProgram *program);
// Makes the program that now runs what /proc/self shows.
void darwin_guest_show_program(const KernelProgram *program);
// Makes guest directory `path` the first process's working directory (-w), before its program is
// looked up. 0 or a negative Linux errno.
int darwin_guest_chdir(const char *path);
// The engine that runs guest code from now on (at start, or execve into another); `engine` must
// stay valid.
void darwin_guest_set_signal_engine(const DarwinSignalEngine *engine);
// `process`, of one thread, goes on in `engine` (execve of a program its own does not run, or the
// worker's choice before the first one), its interruptions as `signals` says; its children start there.
void darwin_guest_process_set_engine(KernelProcess *process, const DarwinGuestEngine *engine,
                                     const DarwinSignalEngine *signals);
void darwin_guest_set_engine(const DarwinGuestEngine *engine);

// The thread goes on as `previous`, this host thread's, which it detaches: its task is `thread`'s
// from here on (then darwin_guest_thread_attach).
void darwin_guest_thread_take_over(DarwinGuestThread *thread, DarwinGuestThread *previous);

// `thread` (its task and tid set) is one of its process's, run by host thread `host`, from now
// until it is detached. Attach with the creator's clone holding the process's ALL locks, detach with
// the thread's SIGNAL locks held (the thread list is SIGNAL's in core); neither with the engine's lock.
void darwin_guest_thread_attach(DarwinGuestThread *thread, pthread_t host);
void darwin_guest_thread_detach(DarwinGuestThread *thread);
// Called only by a standalone worker. The other socket end belongs solely to its supervisor.
int darwin_guest_watch_supervisor(int lifetime);
// pthread_create for the worker: the new thread starts with every host signal blocked, until it
// enters the guest thread it runs.
int darwin_guest_create_host_thread(pthread_t *thread, void *(*start)(void *), void *argument);
// The calling host thread runs `thread` from now on, and takes host signals.
void darwin_guest_thread_enter(DarwinGuestThread *thread);
// The guest thread the calling host thread runs, or NULL.
DarwinGuestThread *darwin_guest_thread_current(void);
// The live thread with guest tid `tid` of the calling process, or NULL. With the process's SIGNAL
// locks held, which keep it from ending.
DarwinGuestThread *darwin_guest_thread_find(int32_t tid);
// Makes `thread` look at its signals soon: a host call it waits in fails with EINTR, and guest
// code it runs stops where the engine can stop it (DarwinSignalEngine.interrupt).
void darwin_guest_kick(DarwinGuestThread *thread);

void darwin_guest_image(uint64_t base, size_t size, uint64_t brk);
void darwin_guest_process_image(KernelProcess *process, uint64_t base, size_t size, uint64_t brk);
void darwin_guest_on_exit(int status);
// A signal's number on the other system, or 0 where it has none.
int darwin_linux_to_darwin_sig(int lsig);
int darwin_darwin_to_linux_sig(int dsig);
// The host descriptor of guest descriptor `fd` when the guest may map it (darwin_file_mappable),
// else -1.
int darwin_guest_file(int fd);
int darwin_guest_lower_file(int fd);
struct DarwinCacheSeed **darwin_guest_cache_seed(const GuestMemory *memory);
int darwin_guest_trace_fd(void);
int darwin_guest_root_device_status(uint64_t *status);
int darwin_guest_sandbox_builtin(const char *name, uint8_t *output, size_t *size);
int64_t darwin_guest_map_shared_object(const struct MmSource *source, uint64_t offset, uint64_t size, unsigned protection);
int darwin_linux_errno(int error);

#endif
