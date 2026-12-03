#ifndef ELF_RUNTIME_DARWIN_GUEST_H
#define ELF_RUNTIME_DARWIN_GUEST_H

#include <pthread.h>
#include <stdatomic.h>
#include "../core/guest.h"
#include "../core/task.h"

extern const GuestHost darwin_guest_host;
typedef int (*DarwinGuestExec)(int fd, const char *path, size_t argc, char **argv, size_t envc, char **envp);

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

// The guest process this worker runs (core/task.h), set up by darwin_guest_init.
KernelProcess *darwin_guest_process(void);
int darwin_guest_init(GuestMemory *memory, int rootfs, int in_instance, DarwinGuestExec exec,
                      pthread_mutex_t *process_lock);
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

GuestFdResource darwin_native_file(int fd);
GuestFdResource darwin_stream_file(int fd);
int darwin_import_character_file(int fd, GuestFdResource *resource);
int darwin_guest_set_executable(int fd, int mount);
void darwin_guest_image(uint64_t base, size_t size, uint64_t brk);
void darwin_guest_on_exec(void);
// A signal's number on the other system, or 0 where it has none.
int darwin_linux_to_darwin_sig(int lsig);
int darwin_darwin_to_linux_sig(int dsig);
int darwin_guest_file(int fd);
int darwin_path_only(GuestFdResource resource);
int darwin_linux_errno(int error);

#endif
