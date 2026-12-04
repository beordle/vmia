#ifndef VMIA_LINUX_SESSION_H
#define VMIA_LINUX_SESSION_H

#include "checkpoint.h"
#include "../core/session_checkpoint.h"
#include <pthread.h>
#include <stdatomic.h>

enum { LINUX_SESSION_WORKERS = 16, LINUX_SESSION_THREADS = 64, LINUX_SESSION_OBJECTS = 256 };

enum { SESSION_WAIT_NONE, SESSION_WAIT_PIPE_READ, SESSION_WAIT_FUTEX };
enum { SESSION_WAIT_TIMED = 1, SESSION_WAIT_REALTIME = 2, SESSION_WAIT_PRIVATE = 4 };

typedef struct {
    uint64_t address;
    union { uint64_t description; uint64_t order; };
    union { uint64_t length; uint64_t expected; };
    int64_t deadline_sec, deadline_nsec;
    uint32_t kind, flags, mask, completed;
} LinuxSessionWait;

typedef struct {
    LinuxGuestRegisters registers;
    uint64_t mask, clear_tid;
    uint32_t tid;
    uint32_t reserved;
    LinuxSessionWait wait;
    LinuxXsaveState xsave;
} LinuxSessionThread;

typedef struct {
    LinuxSessionWait record;
    GuestBacking backing;
    uint64_t position;
    int32_t host_tid;
} LinuxSessionWaitSlot;

typedef struct {
    uint64_t first, end;
    uint32_t pid, parent, threads, flags;
} LinuxSessionWorker;

typedef struct {
    uint64_t offset, size, key, device, inode, position, bytes, mtime_sec, mtime_nsec, ctime_sec, ctime_nsec;
    uint32_t kind, flags;
} LinuxSessionObject;

typedef struct {
    char magic[8];
    uint32_t version, machine, page, workers, objects, reserved;
    uint64_t length, hwcap, hwcap2;
    LinuxBundleIdentity bundle;
    LinuxSessionWorker worker[LINUX_SESSION_WORKERS];
    LinuxSessionObject object[LINUX_SESSION_OBJECTS];
} LinuxSessionHeader;

typedef struct {
    pthread_mutex_t gate, io;
    pthread_cond_t changed;
    SessionCheckpoint core;
    _Atomic uint64_t next_description;
    _Atomic int page_error;
    LinuxSessionHeader header;
    int32_t host_pid[LINUX_SESSION_WORKERS];
    LinuxSessionWaitSlot slots[LINUX_SESSION_WORKERS][LINUX_SESSION_THREADS];
    uint64_t wait_sequence;
    uint64_t cursor;
} LinuxSession;

extern LinuxSession *linux_session;
extern unsigned linux_session_worker;

int linux_session_open(const LinuxLaunch *launch, GuestMachine machine, size_t page);
uint64_t linux_session_fd_id(void);
int linux_session_track_mapping(int host);
int linux_session_save_worker(unsigned index, uintptr_t arena, const LinuxMemory *memory,
                              const LinuxSessionThread *threads, unsigned count, const char **detail);
int linux_session_publish(void);
void linux_session_discard(void);
int linux_session_open_objects(void);
int linux_session_load_worker(unsigned index, uintptr_t *arena, LinuxMemory *memory,
                              LinuxSessionThread *threads, const char **detail);
void linux_session_close_objects(void);
int linux_session_wait(void);
int linux_session_pipe_reader(const GuestFileDescription *file);
const GuestFileDescription *linux_session_find_description(uint64_t id);

#endif
