#ifndef VMIA_DARWIN_SESSION_INTERNAL_H
#define VMIA_DARWIN_SESSION_INTERNAL_H

#include "session.h"
#include <pthread.h>
#include <stdatomic.h>

enum { SESSION_VERSION_BASE = 1, SESSION_VERSION_OBJECTS = 2, SESSION_VERSION = 3, SESSION_PAGE = 16384,
       MAX_MEMORY = 2u << 30, MAX_PIPE = 1u << 20 };
enum { OBJECT_FILE = 1, OBJECT_PIPE, OBJECT_MEMORY, OBJECT_DESKTOP_STREAM, OBJECT_EVENT_COUNTER };
enum { FUTEX_WAIT = 0, FUTEX_WAKE = 1, FUTEX_WAIT_BITSET = 9, FUTEX_WAKE_BITSET = 10 };

typedef struct {
    uint64_t offset, length;
    union {
        struct { uint64_t device, inode; };
        struct { uint64_t counter_owner, counter_description; };
    };
    union { uint64_t file_offset, stream_description, counter_value; };
    uint64_t timestamp;
    uint32_t kind, flags, used, reserved;
    char path[KERNEL_VFS_PATH_MAX];
} SessionObject;

typedef struct {
    char magic[8];
    uint32_t version, page, workers, objects, machine, reserved;
    uint64_t size, arena, hwcap;
    DarwinCheckpointIdentity elf;
    DarwinSessionProcess process[DARWIN_SESSION_WORKERS];
    SessionObject object[DARWIN_SESSION_OBJECTS];
} SessionHeader;

typedef struct {
    DarwinCheckpointState state;
    uint32_t regions, fds, fd_limit, reserved;
    DarwinSessionRegion stack;
} SessionProcess;

typedef struct {
    uint32_t tid, reserved;
    uint64_t key, position;
    DarwinSessionThread thread;
} ThreadSlot;

typedef struct {
    uint64_t dev[2], ino[2], description;
    unsigned kind;
} Source;

struct DarwinSession {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    SessionCheckpoint core;
    _Atomic unsigned freeze;
    _Atomic unsigned freeze_requested;
    int saving, published;
    unsigned sources, next_tid;
    uint64_t next_description;
    uint64_t cursor;
    uint64_t phase_started;
    pid_t hosts[DARWIN_SESSION_WORKERS];
    unsigned live[DARWIN_SESSION_WORKERS];
    ThreadSlot slots[DARWIN_SESSION_WORKERS][DARWIN_SESSION_THREADS];
    Source source[DARWIN_SESSION_OBJECTS];
    SessionHeader header;
};

#endif
