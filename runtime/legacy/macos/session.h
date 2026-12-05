#ifndef VMIA_DARWIN_SESSION_H
#define VMIA_DARWIN_SESSION_H

#include "checkpoint.h"
#include "../core/session_checkpoint.h"
#include "../core/waiter.h"
#include <sys/types.h>

enum { DARWIN_SESSION_WORKERS = 8, DARWIN_SESSION_THREADS = 32, DARWIN_SESSION_OBJECTS = 128 };
enum { DARWIN_WAIT_NONE, DARWIN_WAIT_PIPE, DARWIN_WAIT_FUTEX, DARWIN_WAIT_TIMED_POLL };
enum { DARWIN_WAIT_PRIVATE = 1, DARWIN_WAIT_TIMED = 2, DARWIN_WAIT_REALTIME = 4 };
enum { DARWIN_SESSION_FROZEN = -4096 };

typedef struct {
    uint64_t address, length, description, deadline;
    uint32_t kind, flags, mask, complete;
} DarwinSessionWait;

typedef struct {
    AArch64GuestRegisters registers;
    uint64_t signal_mask, clear_tid, robust_list;
    uint32_t tid, reserved;
    DarwinSessionWait wait;
} DarwinSessionThread;

typedef struct {
    uint64_t start, size, offset;
    uint32_t permissions, flags, object, file_prefix_pages_plus_one;
} DarwinSessionRegion;

typedef struct {
    uint64_t id;
    uint32_t slot, flags, object, end;
    uint32_t status, reserved;
} DarwinSessionFd;

typedef struct {
    uint64_t first, end;
    uint32_t pid, parent, threads, reserved;
} DarwinSessionProcess;

typedef struct DarwinSession DarwinSession;
extern DarwinSession *darwin_session;
extern _Thread_local unsigned darwin_session_thread_slot;

int darwin_session_control_create(int fd, DarwinSession **out);
int darwin_session_control_import(int fd, DarwinSession **out);
void darwin_session_control_freeze(DarwinSession *);
void darwin_session_control_destroy(DarwinSession *);
int darwin_session_attach(int control, int snapshot, int saving, const DarwinCheckpointIdentity *identity, uint64_t hwcap);
void darwin_session_desktop_broker(int descriptor);
int darwin_session_in_desktop(void);
int darwin_session_service(DarwinSession *, int snapshot, const char *temporary, const char *destination, int freeze);
void darwin_session_kill(DarwinSession *);
int darwin_session_saved(DarwinSession *);
int darwin_session_committed(DarwinSession *);
int darwin_session_saving(void);
int darwin_session_freezing(void);
unsigned darwin_session_pid(void);
unsigned darwin_session_parent(void);
int darwin_session_fork_begin(void);
void darwin_session_fork_end(int slot, pid_t host, unsigned parent);
pid_t darwin_session_wait_host(int guest);
int darwin_session_wait_guest(pid_t host);
int darwin_session_add_thread(unsigned *slot, unsigned *tid);
void darwin_session_exit_thread(unsigned slot);
uint64_t darwin_session_file_id(void);
int darwin_session_make_pipe(int fd[2], int nonblock);
int darwin_session_track_pipe(const int fd[2]);
int darwin_session_track_memory(int fd);
DarwinSessionWait darwin_session_wait_record(void);
int darwin_session_is_pipe(GuestFdResource, int *end);
int64_t darwin_session_pipe_io(int fd, void *, size_t, int, uint64_t, uint64_t, const KernelBlockHooks *);
int64_t darwin_session_futex_io(const GuestMemory *, const uint64_t[6], const KernelBlockHooks *);
int64_t darwin_session_resume_wait(const GuestMemory *, const DarwinSessionWait *, const KernelBlockHooks *);
int darwin_session_park(const DarwinSessionThread *, const GuestMemory *, const DarwinCheckpointState *,
                        const GuestFdTable *, const KernelBlockHooks *);
int darwin_session_restore_group(int broker);
int darwin_session_restore_worker(GuestMemory *, DarwinCheckpointState *, GuestFdTable *,
                                  DarwinSessionThread *, unsigned *count);
int darwin_session_restore_ready(const GuestMemory *, DarwinSessionWait *);
int darwin_session_restore_barrier(void);
uint64_t darwin_session_arena(void);
void darwin_session_fail(int error);

#endif
