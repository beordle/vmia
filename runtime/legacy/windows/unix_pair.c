#include "unix_pair.h"
#include "host_dir.h"
#include "../core/errno_map.h"
#include "../core/fd_events.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

enum {
    SHARED_SECTION, SHARED_MUTEX, READABLE_0, READABLE_1, WRITABLE_0, WRITABLE_1,
    RIGHTS_LIMIT = 253, MAX_IOV = 1024, OWNERS_LIMIT = 256,
    LINUX_MSG_PEEK = 2, LINUX_MSG_CTRUNC = 8, LINUX_MSG_TRUNC = 0x20,
    LINUX_MSG_DONTWAIT = 0x40, LINUX_MSG_NOSIGNAL = 0x4000,
    LINUX_MSG_CMSG_CLOEXEC = 0x40000000, SOL_SOCKET_LINUX = 1, SCM_RIGHTS_LINUX = 1,
};

typedef struct {
    enum { RIGHT_FILE, RIGHT_PAIR } kind;
    union {
        struct { HANDLE handle, anchor, status; unsigned flags; } file;
        WindowsUnixPairState pair;
    } value;
} UnixRight;

typedef struct {
    uint64_t position;
    UnixRight right;
} QueuedRight;

typedef struct {
    uint64_t read_at, write_at;
    unsigned first_right, right_count;
    unsigned read_waiters, write_waiters;
    unsigned char bytes[KERNEL_PIPE_CAP];
    QueuedRight rights[RIGHTS_LIMIT];
} UnixRing;

typedef struct {
    DWORD pid;
    FILETIME started;
    unsigned refs[2];
} UnixOwner;

typedef struct {
    volatile LONG exported;
    int packet;
    volatile LONG refs[2];
    unsigned shutdown[2];
    volatile LONG flags[2];
    int broken;
    uint64_t last_reap;
    UnixRing rings[2];
    UnixOwner owners[OWNERS_LIMIT];
} UnixSharedPair;

typedef struct {
    HANDLE handles[WINDOWS_UNIX_PAIR_HANDLES];
    UnixSharedPair *shared;
    unsigned refs;
} UnixPair;

typedef struct { UnixPair *pair; unsigned side; } UnixEnd;

enum { SHUT_READ = 1, SHUT_WRITE = 2 };

static WindowsUnixEscrow escrow;
static int used_pairs;
static const KernelFileOps unix_pair_ops;

static int win_error(void) { return -linux_errno_from_win32(GetLastError()); }

static int duplicate(HANDLE from, HANDLE value, HANDLE to, HANDLE *out, BOOL inherit) {
    return DuplicateHandle(from, value, to, out, 0, inherit, DUPLICATE_SAME_ACCESS) ? 0 : win_error();
}

static void close_copy(HANDLE owner, HANDLE handle) {
    if (!handle) return;
    HANDLE self = GetCurrentProcess();
    if (owner == self) CloseHandle(handle);
    else {
        HANDLE local;
        if (DuplicateHandle(owner, handle, self, &local, 0, FALSE, DUPLICATE_CLOSE_SOURCE | DUPLICATE_SAME_ACCESS))
            CloseHandle(local);
    }
}

static int start_escrow(void) {
    if (escrow.process) return 0;
    enum { PATH_LIMIT = 32767 };
    wchar_t *path = malloc(PATH_LIMIT * sizeof(*path));
    wchar_t *command = malloc((PATH_LIMIT + 64) * sizeof(*command));
    if (!path || !command) { free(path); free(command); return -LINUX_ENOMEM; }
    DWORD length = GetModuleFileNameW(NULL, path, PATH_LIMIT);
    SECURITY_ATTRIBUTES attrs = {.nLength = sizeof(attrs), .bInheritHandle = TRUE};
    HANDLE reader = NULL, writer = NULL;
    STARTUPINFOEXW startup = {.StartupInfo.cb = sizeof(startup)};
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
    startup.lpAttributeList = malloc(bytes);
    BOOL initialized = startup.lpAttributeList && InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes);
    BOOL ok = initialized && length && length < PATH_LIMIT && CreatePipe(&reader, &writer, &attrs, 0) &&
              SetHandleInformation(writer, HANDLE_FLAG_INHERIT, 0) &&
              UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                        &reader, sizeof(reader), NULL, NULL);
    PROCESS_INFORMATION child = {0};
    if (ok) {
        int n = swprintf(command, PATH_LIMIT + 64, L"\"%ls\" --unix-fd-escrow %llx", path,
                         (unsigned long long)(uintptr_t)reader);
        ok = n > 0 && CreateProcessW(path, command, NULL, NULL, TRUE,
                                     EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW,
                                     NULL, NULL, &startup.StartupInfo, &child);
    }
    int error = ok ? 0 : -LINUX_EAGAIN;
    if (reader) CloseHandle(reader);
    if (initialized) DeleteProcThreadAttributeList(startup.lpAttributeList);
    free(startup.lpAttributeList);
    free(command);
    free(path);
    if (error) { if (writer) CloseHandle(writer); return error; }
    CloseHandle(child.hThread);
    HANDLE self = GetCurrentProcess(), process;
    BOOL restricted = DuplicateHandle(self, child.hProcess, self, &process, PROCESS_DUP_HANDLE, FALSE, 0);
    if (!restricted) error = win_error();
    CloseHandle(child.hProcess);
    if (error) { CloseHandle(writer); return error; }
    escrow = (WindowsUnixEscrow){process, writer};
    return 0;
}

int windows_unix_escrow_run(HANDLE controller) {
    // Inherited writer leases keep this handle table alive until the last worker exits.
    // Queued objects use DuplicateHandle, so the helper needs no request parser.
    if (GetFileType(controller) != FILE_TYPE_PIPE) return 125;
    unsigned char byte;
    DWORD read_bytes = 0;
    while (ReadFile(controller, &byte, sizeof(byte), &read_bytes, NULL) && read_bytes) {}
    CloseHandle(controller);
    return 0;
}

int windows_unix_escrow_inherit(WindowsUnixEscrow *state, int has_pair) {
    *state = (WindowsUnixEscrow){0};
    if (has_pair) {
        int error = start_escrow();
        if (error) return error;
    }
    if (!escrow.process) return 0;
    HANDLE self = GetCurrentProcess();
    int error = duplicate(self, escrow.process, self, &state->process, TRUE);
    if (!error) error = duplicate(self, escrow.lease, self, &state->lease, TRUE);
    if (error && state->process) { CloseHandle(state->process); state->process = NULL; }
    return error;
}

void windows_unix_escrow_restore(WindowsUnixEscrow state) { escrow = state; }

static int pair_lock(UnixPair *pair) {
    // The worker's FD lock already serializes operations on private pairs.
    if (!__atomic_load_n(&pair->shared->exported, __ATOMIC_ACQUIRE)) return 0;
    DWORD result = WaitForSingleObject(pair->handles[SHARED_MUTEX], INFINITE);
    if (result == WAIT_OBJECT_0) {
        if (!pair->shared->broken) return 1;
        ReleaseMutex(pair->handles[SHARED_MUTEX]);
    } else if (result == WAIT_ABANDONED) {
        pair->shared->broken = 1;
        for (unsigned i = READABLE_0; i < WINDOWS_UNIX_PAIR_HANDLES; ++i) SetEvent(pair->handles[i]);
        ReleaseMutex(pair->handles[SHARED_MUTEX]);
    }
    return -LINUX_EIO;
}

static void pair_unlock(UnixPair *pair, int lock) {
    if (lock) ReleaseMutex(pair->handles[SHARED_MUTEX]);
}

static void pair_export(UnixPair *pair) {
    __atomic_store_n(&pair->shared->exported, 1, __ATOMIC_RELEASE);
}

static void close_pair_state(HANDLE owner, const WindowsUnixPairState *state) {
    for (unsigned i = 0; i < WINDOWS_UNIX_PAIR_HANDLES; ++i) close_copy(owner, state->handles[i]);
}

static int copy_pair_state(HANDLE source, const HANDLE *handles, unsigned side, HANDLE target, BOOL inherit,
                           WindowsUnixPairState *state) {
    *state = (WindowsUnixPairState){.side = side};
    for (unsigned i = 0; i < WINDOWS_UNIX_PAIR_HANDLES; ++i) {
        int error = duplicate(source, handles[i], target, &state->handles[i], inherit);
        if (error) { close_pair_state(target, state); return error; }
    }
    return 0;
}

int windows_unix_pair_inherit(GuestFdResource resource, HANDLE target, BOOL inherit, WindowsUnixPairState *state) {
    const UnixEnd *end = resource.metadata;
    pair_export(end->pair);
    return copy_pair_state(GetCurrentProcess(), end->pair->handles, end->side, target, inherit, state);
}

static uint64_t ring_used(const UnixRing *ring) { return ring->write_at - ring->read_at; }

static int shut_read(const UnixSharedPair *pair, unsigned side) {
    return !__atomic_load_n(&pair->refs[side], __ATOMIC_RELAXED) || (pair->shutdown[side] & SHUT_READ);
}

static int shut_write(const UnixSharedPair *pair, unsigned side) {
    return !__atomic_load_n(&pair->refs[side], __ATOMIC_RELAXED) || (pair->shutdown[side] & SHUT_WRITE);
}

static void notify_ring(UnixPair *pair, unsigned reader) {
    UnixSharedPair *shared = pair->shared;
    UnixRing *ring = &shared->rings[reader];
    if (ring->read_waiters && (ring_used(ring) || shut_write(shared, 1 - reader) || shut_read(shared, reader)))
        SetEvent(pair->handles[READABLE_0 + reader]);
    if (ring->write_waiters)
        SetEvent(pair->handles[WRITABLE_0 + reader]);
}

static void add_end_ref(UnixPair *pair, unsigned side) { InterlockedIncrement(&pair->shared->refs[side]); }

static int register_end(UnixPair *pair, unsigned side) {
    static FILETIME started;
    DWORD pid = GetCurrentProcessId();
    if (!started.dwLowDateTime && !started.dwHighDateTime) {
        FILETIME exited, kernel, user;
        if (!GetProcessTimes(GetCurrentProcess(), &started, &exited, &kernel, &user)) return win_error();
    }
    int lock = pair_lock(pair);
    if (lock < 0) return lock;
    UnixOwner *owner = NULL;
    for (unsigned i = 0; i < OWNERS_LIMIT; ++i) {
        UnixOwner *entry = &pair->shared->owners[i];
        if (entry->pid == pid && !CompareFileTime(&entry->started, &started)) { owner = entry; break; }
        if (!entry->pid && !owner) owner = entry;
    }
    if (owner) {
        owner->pid = pid;
        owner->started = started;
        ++owner->refs[side];
        add_end_ref(pair, side);
    }
    pair_unlock(pair, lock);
    return owner ? 0 : -LINUX_ENFILE;
}

static void drop_right(UnixRight right);

static void discard_ring(UnixPair *pair, unsigned side) {
    // Pull references out before closing them. Passed sockets can reach other rings.
    for (;;) {
        int lock = pair_lock(pair);
        if (lock < 0) return;
        UnixRing *ring = &pair->shared->rings[side];
        ring->read_at = ring->write_at;
        if (!ring->right_count) { pair_unlock(pair, lock); return; }
        UnixRight right = ring->rights[ring->first_right].right;
        ring->first_right = (ring->first_right + 1) % RIGHTS_LIMIT;
        --ring->right_count;
        pair_unlock(pair, lock);
        drop_right(right);
    }
}

static void release_end_ref(UnixPair *pair, unsigned side, int owned) {
    int lock = pair_lock(pair);
    if (lock < 0) return;
    if (owned) {
        DWORD pid = GetCurrentProcessId();
        for (unsigned i = 0; i < OWNERS_LIMIT; ++i) {
            UnixOwner *owner = &pair->shared->owners[i];
            if (owner->pid == pid && owner->refs[side]) {
                if (!--owner->refs[side] && !owner->refs[1 - side]) owner->pid = 0;
                break;
            }
        }
    }
    int last = InterlockedDecrement(&pair->shared->refs[side]) == 0;
    if (last) { notify_ring(pair, side); notify_ring(pair, 1 - side); }
    pair_unlock(pair, lock);
    if (last) discard_ring(pair, side);
}

static int owner_exited(const UnixOwner *owner) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, owner->pid);
    if (!process) return GetLastError() == ERROR_INVALID_PARAMETER;
    FILETIME started, exited, kernel, user;
    int gone = WaitForSingleObject(process, 0) == WAIT_OBJECT_0 ||
               (GetProcessTimes(process, &started, &exited, &kernel, &user) && CompareFileTime(&owner->started, &started));
    CloseHandle(process);
    return gone;
}

static void reap_pair(UnixPair *pair, DWORD exited_pid) {
    if (!__atomic_load_n(&pair->shared->exported, __ATOMIC_ACQUIRE)) return;
    int lock = pair_lock(pair);
    if (lock < 0) return;
    if (!exited_pid) {
        uint64_t now = GetTickCount64();
        if (now - pair->shared->last_reap < 100) { pair_unlock(pair, lock); return; }
        pair->shared->last_reap = now;
    }
    DWORD self = GetCurrentProcessId();
    unsigned closed = 0;
    for (unsigned i = 0; i < OWNERS_LIMIT; ++i) {
        UnixOwner *owner = &pair->shared->owners[i];
        if (!owner->pid || owner->pid == self) continue;
        if (exited_pid ? owner->pid != exited_pid : !owner_exited(owner)) continue;
        for (unsigned side = 0; side < 2; ++side) {
            LONG refs = (LONG)owner->refs[side];
            if (refs && InterlockedExchangeAdd(&pair->shared->refs[side], -refs) == refs) closed |= 1u << side;
        }
        *owner = (UnixOwner){0};
    }
    if (closed) { notify_ring(pair, 0); notify_ring(pair, 1); }
    pair_unlock(pair, lock);
    for (unsigned side = 0; side < 2; ++side)
        if (closed & (1u << side)) discard_ring(pair, side);
}

static void close_backing(UnixPair *pair) {
    if (pair->shared) UnmapViewOfFile(pair->shared);
    for (unsigned i = 0; i < WINDOWS_UNIX_PAIR_HANDLES; ++i)
        if (pair->handles[i]) CloseHandle(pair->handles[i]);
}

static int map_backing(UnixPair *pair, const WindowsUnixPairState *state) {
    *pair = (UnixPair){0};
    memcpy(pair->handles, state->handles, sizeof(pair->handles));
    pair->shared = MapViewOfFile(pair->handles[SHARED_SECTION], FILE_MAP_WRITE, 0, 0, sizeof(UnixSharedPair));
    if (!pair->shared) { int error = win_error(); close_backing(pair); return error; }
    return 0;
}

static void close_end(void *metadata) {
    UnixEnd *end = metadata;
    UnixPair *pair = end->pair;
    release_end_ref(pair, end->side, 1);
    free(end);
    if (!--pair->refs) { close_backing(pair); free(pair); }
}

static GuestFdResource make_resource(UnixEnd *end, UnixPair *pair, unsigned side) {
    *end = (UnixEnd){pair, side};
    ++pair->refs;
    used_pairs = 1;
    return (GuestFdResource){.kind = GUEST_FILE_KERNEL, .metadata = end, .ops = &unix_pair_ops};
}

static int restore_end(const WindowsUnixPairState *state, GuestFdResource *resource) {
    UnixPair *pair = malloc(sizeof(*pair));
    UnixEnd *end = malloc(sizeof(*end));
    if (!pair || !end) {
        free(pair); free(end);
        close_pair_state(GetCurrentProcess(), state);
        return -LINUX_ENOMEM;
    }
    int error = map_backing(pair, state);
    if (error) { free(pair); free(end); return error; }
    error = register_end(pair, state->side);
    if (error) { close_backing(pair); free(pair); free(end); return error; }
    *resource = make_resource(end, pair, state->side);
    return 0;
}

int windows_unix_pair_restore(const WindowsUnixPairState *state, GuestFdResource *resource) {
    if (state->side > 1) { close_pair_state(GetCurrentProcess(), state); return -LINUX_EINVAL; }
    return restore_end(state, resource);
}

int windows_unix_pair_resource(GuestFdResource resource) { return resource.ops == &unix_pair_ops; }

int windows_unix_packet_resource(GuestFdResource resource) {
    return windows_unix_pair_resource(resource) && ((UnixEnd *)resource.metadata)->pair->shared->packet;
}

int windows_unix_pair_create(GuestFdTable *files, int type, unsigned flags, int fds[2]) {
    if (type != 1 && type != 2 && type != 5) return -LINUX_ESOCKTNOSUPPORT;
    int error = 0;
    UnixPair *pair = malloc(sizeof(*pair));
    UnixEnd *ends[2] = {malloc(sizeof(*ends[0])), malloc(sizeof(*ends[1]))};
    if (!pair || !ends[0] || !ends[1]) {
        free(pair); free(ends[0]); free(ends[1]);
        return -LINUX_ENOMEM;
    }
    WindowsUnixPairState state = {0};
    state.handles[SHARED_SECTION] = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0,
                                                       sizeof(UnixSharedPair), NULL);
    state.handles[SHARED_MUTEX] = CreateMutexW(NULL, FALSE, NULL);
    for (unsigned i = READABLE_0; i < WINDOWS_UNIX_PAIR_HANDLES; ++i)
        state.handles[i] = CreateEventW(NULL, TRUE, FALSE, NULL);
    for (unsigned i = 0; i < WINDOWS_UNIX_PAIR_HANDLES; ++i)
        if (!state.handles[i]) error = -LINUX_ENOMEM;
    if (error) close_pair_state(GetCurrentProcess(), &state);
    else error = map_backing(pair, &state);
    if (error) { free(pair); free(ends[0]); free(ends[1]); return error; }
    pair->shared->packet = type != 1;
    for (unsigned i = 0; i < 2; ++i) {
        error = register_end(pair, i);
        if (error) { close_backing(pair); free(pair); free(ends[0]); free(ends[1]); return error; }
        pair->shared->flags[i] = KOPEN_RDWR | (flags & KOPEN_NONBLOCK);
    }
    GuestFdResource first = make_resource(ends[0], pair, 0), second = make_resource(ends[1], pair, 1);
    unsigned fd_flags = (flags & KOPEN_CLOEXEC) ? GUEST_FD_CLOEXEC : 0;
    fds[0] = guest_fd_add(files, first, fd_flags);
    if (fds[0] < 0) { close_end(ends[1]); return fds[0]; }
    fds[1] = guest_fd_add(files, second, fd_flags);
    if (fds[1] < 0) { guest_fd_close(files, fds[0]); return fds[1]; }
    return 0;
}

void windows_unix_close_pairs(GuestFdTable *files) {
    if (!used_pairs) return;
    for (unsigned w = 0; w < GUEST_FD_BITMAP_WORDS; ++w) {
        for (uint64_t bits = files->used_bitmap[w]; bits; bits &= bits - 1) {
            int fd = (int)(64 * w + __builtin_ctzll(bits));
            const GuestFdResource *resource = guest_fd_get(files, fd);
            if (resource && windows_unix_pair_resource(*resource)) guest_fd_close(files, fd);
        }
    }
}

void windows_unix_reap_pairs(GuestFdTable *files, DWORD pid) {
    if (!used_pairs) return;
    for (unsigned w = 0; w < GUEST_FD_BITMAP_WORDS; ++w) {
        for (uint64_t bits = files->used_bitmap[w]; bits; bits &= bits - 1) {
            const GuestFdResource *resource = guest_fd_get(files, (int)(64 * w + __builtin_ctzll(bits)));
            if (resource && windows_unix_pair_resource(*resource)) {
                UnixEnd *end = resource->metadata;
                reap_pair(end->pair, pid);
            }
        }
    }
}

static void drop_right(UnixRight right) {
    if (right.kind == RIGHT_PAIR) {
        WindowsUnixPairState local;
        const WindowsUnixPairState *saved = &right.value.pair;
        if (!copy_pair_state(escrow.process, saved->handles, saved->side, GetCurrentProcess(), FALSE, &local)) {
            UnixPair pair;
            if (!map_backing(&pair, &local)) {
                release_end_ref(&pair, local.side, 0);
                close_backing(&pair);
            }
        }
        close_pair_state(escrow.process, saved);
    } else {
        close_copy(escrow.process, right.value.file.handle);
        close_copy(escrow.process, right.value.file.anchor);
        close_copy(escrow.process, right.value.file.status);
    }
}

static int copy_file_right(UnixRight *out, const UnixRight *right, HANDLE owner, HANDLE target) {
    *out = *right;
    out->value.file.handle = out->value.file.anchor = out->value.file.status = NULL;
    int error = duplicate(owner, right->value.file.handle, target, &out->value.file.handle, FALSE);
    if (!error && right->value.file.anchor)
        error = duplicate(owner, right->value.file.anchor, target, &out->value.file.anchor, FALSE);
    if (!error) error = duplicate(owner, right->value.file.status, target, &out->value.file.status, FALSE);
    if (error) {
        close_copy(target, out->value.file.handle);
        close_copy(target, out->value.file.anchor);
    }
    return error;
}

static int export_right(GuestFdResource resource, UnixRight *right) {
    HANDLE self = GetCurrentProcess();
    if (windows_unix_pair_resource(resource)) {
        UnixEnd *end = resource.metadata;
        right->kind = RIGHT_PAIR;
        int error = windows_unix_pair_inherit(resource, escrow.process, FALSE, &right->value.pair);
        if (!error) add_end_ref(end->pair, end->side);
        return error;
    }
    unsigned flags;
    HANDLE file = windows_host_file_handle(resource, &flags);
    if (file == INVALID_HANDLE_VALUE || windows_host_directory_path(resource)) return -LINUX_EOPNOTSUPP;
    HANDLE anchor = NULL;
    (void)windows_memfd_backing(resource, &anchor);
    UnixRight local = {.kind = RIGHT_FILE,
                       .value.file = {.handle = file, .anchor = anchor, .flags = flags}};
    int error = windows_host_file_share_flags(resource, &local.value.file.status);
    return error ? error : copy_file_right(right, &local, self, escrow.process);
}

static int copy_queued_right(UnixRight *copy, const UnixRight *right) {
    *copy = *right;
    if (right->kind != RIGHT_PAIR)
        return copy_file_right(copy, right, escrow.process, escrow.process);
    const WindowsUnixPairState *saved = &right->value.pair;
    HANDLE section;
    int error = duplicate(escrow.process, saved->handles[SHARED_SECTION], GetCurrentProcess(), &section, FALSE);
    if (error) return error;
    UnixSharedPair *shared = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(*shared));
    CloseHandle(section);
    if (!shared) return win_error();
    error = copy_pair_state(escrow.process, saved->handles, saved->side, escrow.process, FALSE, &copy->value.pair);
    if (!error) InterlockedIncrement(&shared->refs[saved->side]);
    UnmapViewOfFile(shared);
    return error;
}

static int import_right(GuestFdTable *files, const UnixRight *right, unsigned fd_flags) {
    GuestFdResource resource;
    int error;
    if (right->kind == RIGHT_PAIR) {
        const WindowsUnixPairState *saved = &right->value.pair;
        WindowsUnixPairState local;
        error = copy_pair_state(escrow.process, saved->handles, saved->side, GetCurrentProcess(), FALSE, &local);
        if (!error) error = windows_unix_pair_restore(&local, &resource);
    } else {
        UnixRight local;
        error = copy_file_right(&local, right, escrow.process, GetCurrentProcess());
        if (error) return error;
        error = windows_host_file_import_shared(local.value.file.handle, local.value.file.anchor,
                                                 local.value.file.flags, local.value.file.status, &resource);
    }
    return error ? error : guest_fd_add(files, resource, fd_flags);
}

static void ring_copy(UnixRing *ring, uint64_t position, void *buffer, size_t size, int writing) {
    size_t offset = position & (KERNEL_PIPE_CAP - 1);
    size_t first = KERNEL_PIPE_CAP - offset;
    if (first > size) first = size;
    if (writing) {
        memcpy(ring->bytes + offset, buffer, first);
        if (size > first) memcpy(ring->bytes, (const char *)buffer + first, size - first);
    } else {
        memcpy(buffer, ring->bytes + offset, first);
        if (size > first) memcpy((char *)buffer + first, ring->bytes, size - first);
    }
}

static int64_t send_data(UnixEnd *end, const void *buffer, size_t size, const UnixRight *rights, unsigned count) {
    UnixPair *pair = end->pair;
    size_t prefix = pair->shared->packet ? sizeof(uint32_t) : 0;
    if (!prefix && !size) return 0;
    if (prefix && size > KERNEL_PIPE_CAP - prefix) return -LINUX_EMSGSIZE;
    unsigned reader = 1 - end->side;
    UnixRing *ring = &pair->shared->rings[reader];
    int lock = pair_lock(pair);
    if (lock < 0) return lock;
    int64_t result;
    size_t available = KERNEL_PIPE_CAP - ring_used(ring);
    if (shut_write(pair->shared, end->side) || shut_read(pair->shared, reader)) result = -LINUX_EPIPE;
    else if (!available || (prefix && size + prefix > available) || count > RIGHTS_LIMIT - ring->right_count)
        result = -LINUX_EAGAIN;
    else {
        if (size > available) size = available;
        for (unsigned i = 0; i < count; ++i) {
            unsigned index = (ring->first_right + ring->right_count++) % RIGHTS_LIMIT;
            ring->rights[index] = (QueuedRight){ring->write_at, rights[i]};
        }
        if (prefix) {
            uint32_t length = (uint32_t)size;
            ring_copy(ring, ring->write_at, &length, prefix, 1);
            ring->write_at += prefix;
        }
        if (size) ring_copy(ring, ring->write_at, (void *)buffer, size, 1);
        ring->write_at += size;
        if (ring->read_waiters) SetEvent(pair->handles[READABLE_0 + reader]);
        result = (int64_t)size;
    }
    pair_unlock(pair, lock);
    return result;
}

static int64_t receive_data(UnixEnd *end, void *buffer, size_t len, int message, int peek,
                            UnixRight **received, unsigned *count, unsigned *packet_length) {
    UnixPair *pair = end->pair;
    size_t prefix = pair->shared->packet ? sizeof(uint32_t) : 0;
    if (!len && (!prefix || !packet_length)) return 0;
    UnixRing *ring = &pair->shared->rings[end->side];
    int lock = pair_lock(pair);
    if (lock < 0) return lock;
    size_t take = ring_used(ring);
    if (!take || shut_read(pair->shared, end->side)) {
        int eof = shut_read(pair->shared, end->side) || shut_write(pair->shared, 1 - end->side);
        pair_unlock(pair, lock);
        return eof ? 0 : -LINUX_EAGAIN;
    }
    size_t consume;
    if (prefix) {
        uint32_t length;
        if (take < prefix) { pair_unlock(pair, lock); return -LINUX_EIO; }
        ring_copy(ring, ring->read_at, &length, prefix, 0);
        if (length > take - prefix) { pair_unlock(pair, lock); return -LINUX_EIO; }
        consume = prefix + length;
        take = len < length ? len : length;
        if (packet_length) *packet_length = length;
    } else {
        if (take > len) take = len;
        consume = take;
    }
    unsigned found = 0;
    uint64_t first = 0;
    while (found < ring->right_count) {
        const QueuedRight *item = &ring->rights[(ring->first_right + found) % RIGHTS_LIMIT];
        uint64_t distance = item->position - ring->read_at;
        if (distance >= consume) break;
        if (found && message && item->position != first) { consume = take = distance; break; }
        first = item->position;
        ++found;
    }
    if (found && (!peek || message)) {
        UnixRight *items = malloc(found * sizeof(*items));
        if (!items) { pair_unlock(pair, lock); return -LINUX_ENOMEM; }
        int error = 0;
        unsigned i;
        for (i = 0; i < found; ++i) {
            const UnixRight *right = &ring->rights[(ring->first_right + i) % RIGHTS_LIMIT].right;
            if (peek) {
                error = copy_queued_right(&items[i], right);
                if (error) break;
            } else items[i] = *right;
        }
        if (error) {
            pair_unlock(pair, lock);
            while (i) drop_right(items[--i]);
            free(items);
            return error;
        }
        *received = items;
        *count = found;
    }
    if (take) ring_copy(ring, ring->read_at + prefix, buffer, take, 0);
    if (!peek) {
        ring->read_at += consume;
        if (found) {
            ring->first_right = (ring->first_right + found) % RIGHTS_LIMIT;
            ring->right_count -= found;
        }
        if (ring->write_waiters) SetEvent(pair->handles[WRITABLE_0 + end->side]);
    }
    pair_unlock(pair, lock);
    return (int64_t)take;
}

static int wait_for_io(UnixEnd *end, int writing, size_t size, unsigned rights, const KernelBlockHooks *hooks) {
    UnixPair *pair = end->pair;
    reap_pair(pair, 0);
    unsigned reader = writing ? 1 - end->side : end->side;
    UnixRing *ring = &pair->shared->rings[reader];
    HANDLE event = pair->handles[(writing ? WRITABLE_0 : READABLE_0) + reader];
    int lock = pair_lock(pair);
    if (lock < 0) return lock;
    int ready = shut_read(pair->shared, reader) || shut_write(pair->shared, 1 - reader);
    size_t required = pair->shared->packet ? size + sizeof(uint32_t) : 1;
    ready |= writing ? required <= KERNEL_PIPE_CAP - ring_used(ring) && rights <= RIGHTS_LIMIT - ring->right_count
                     : ring_used(ring) != 0;
    if (ready) { pair_unlock(pair, lock); return 0; }
    unsigned *waiters = writing ? &ring->write_waiters : &ring->read_waiters;
    ++*waiters;
    ResetEvent(event);
    pair_unlock(pair, lock);
    if (hooks->unlock_before_sleep) hooks->unlock_before_sleep(hooks->ctx);
    DWORD result = WaitForSingleObject(event, 100);
    if (hooks->lock_after_sleep) hooks->lock_after_sleep(hooks->ctx);
    lock = pair_lock(pair);
    if (lock < 0) return lock;
    --*waiters;
    pair_unlock(pair, lock);
    return result == WAIT_OBJECT_0 || result == WAIT_TIMEOUT ? 0 : -LINUX_EIO;
}

static int pair_wait_io(void *obj, int writing, size_t size, const KernelBlockHooks *hooks) {
    return wait_for_io(obj, writing, size, 0, hooks);
}

static int64_t pair_read(void *obj, void *buffer, size_t size, unsigned flags) {
    (void)flags;
    UnixRight *rights = NULL;
    unsigned count = 0;
    int64_t result = receive_data(obj, buffer, size, 0, 0, &rights, &count, NULL);
    if (rights) {
        for (unsigned i = 0; i < count; ++i) drop_right(rights[i]);
        free(rights);
    }
    return result;
}

static int64_t pair_write(void *obj, const void *buffer, size_t size, unsigned flags) {
    (void)flags;
    return send_data(obj, buffer, size, NULL, 0);
}

static int pair_get_flags(void *obj) {
    UnixEnd *end = obj;
    return __atomic_load_n(&end->pair->shared->flags[end->side], __ATOMIC_RELAXED);
}

static int pair_set_flags(void *obj, unsigned flags) {
    UnixEnd *end = obj;
    __atomic_store_n(&end->pair->shared->flags[end->side], KOPEN_RDWR | (flags & KOPEN_NONBLOCK), __ATOMIC_RELAXED);
    return 0;
}

static uint32_t pair_poll_mask(void *obj) {
    UnixEnd *end = obj;
    UnixPair *pair = end->pair;
    unsigned peer = 1 - end->side;
    int lock = pair_lock(pair);
    if (lock < 0) return GUEST_EVENT_ERR;
    UnixSharedPair *shared = pair->shared;
    int eof = shut_read(shared, end->side) || shut_write(shared, peer);
    uint32_t mask = ring_used(&shared->rings[end->side]) || eof ? GUEST_EVENT_IN : 0;
    if (eof) mask |= GUEST_EVENT_RDHUP;
    if (shut_read(shared, peer) && shut_write(shared, peer)) mask |= GUEST_EVENT_HUP;
    if (shut_write(shared, end->side) || shut_read(shared, peer) || ring_used(&shared->rings[peer]) < KERNEL_PIPE_CAP)
        mask |= GUEST_EVENT_OUT;
    pair_unlock(pair, lock);
    return mask;
}

static int64_t pair_resample(void *obj) {
    UnixEnd *end = obj;
    reap_pair(end->pair, 0);
    // poll/epoll may wait on mixed native/Winsock descriptors. Sample the shared
    // rings with the same bounded fallback as other non-Winsock host objects.
    return kernel_clock_monotonic_ns() + 5000000;
}

static void pair_poll_generations(void *obj, uint64_t *read, uint64_t *write) {
    UnixEnd *end = obj;
    UnixPair *pair = end->pair;
    int lock = pair_lock(pair);
    if (lock < 0) return;
    *read = pair->shared->rings[end->side].write_at;
    *write = pair->shared->rings[1 - end->side].read_at;
    pair_unlock(pair, lock);
}

static int64_t pair_ioctl(void *obj, uint32_t request, void *arg) {
    if (request != KERNEL_FIONREAD || !arg) return -LINUX_ENOTTY;
    UnixEnd *end = obj;
    int lock = pair_lock(end->pair);
    if (lock < 0) return lock;
    UnixRing *ring = &end->pair->shared->rings[end->side];
    int32_t bytes = (int32_t)ring_used(ring);
    if (bytes && end->pair->shared->packet) ring_copy(ring, ring->read_at, &bytes, sizeof(bytes), 0);
    pair_unlock(end->pair, lock);
    memcpy(arg, &bytes, sizeof(bytes));
    return 0;
}

static int pair_stat(void *obj, KernelStat *out) {
    (void)obj;
    *out = (KernelStat){.mode = 0140777, .nlink = 1, .uid = GUEST_DEFAULT_UID, .gid = GUEST_DEFAULT_GID,
                        .blksize = 4096};
    return 0;
}

static int pair_shutdown(void *obj, int how) {
    if (how < 0 || how > 2) return -LINUX_EINVAL;
    UnixEnd *end = obj;
    UnixPair *pair = end->pair;
    int lock = pair_lock(pair);
    if (lock < 0) return lock;
    unsigned mask = how == 2 ? SHUT_READ | SHUT_WRITE : 1u << how;
    pair->shared->shutdown[end->side] |= mask;
    notify_ring(pair, end->side);
    notify_ring(pair, 1 - end->side);
    pair_unlock(pair, lock);
    if (mask & SHUT_READ) discard_ring(pair, end->side);
    return 0;
}

static const KernelFileOps unix_pair_ops = {
    .read = pair_read, .write = pair_write, .wait_io = pair_wait_io,
    .get_flags = pair_get_flags, .set_flags = pair_set_flags,
    .poll_mask = pair_poll_mask, .poll_generations = pair_poll_generations, .next_deadline_ns = pair_resample,
    .ioctl = pair_ioctl, .stat = pair_stat, .shutdown = pair_shutdown, .close = close_end,
};

static int accessible(const GuestSockets *sockets, uint64_t address, size_t size, unsigned permissions) {
    return guest_memory_prefix(sockets->memory, (GuestAddress){address}, size, permissions) == size;
}

static int parse_fds(const GuestSockets *sockets, const GuestSocketMessage *msg, int *fds, unsigned *count) {
    if (msg->control_length > KERNEL_PIPE_CAP) return -LINUX_EINVAL;
    size_t length = (size_t)msg->control_length;
    if (!length) return 0;
    if (!accessible(sockets, msg->control, length, GUEST_READ)) return -LINUX_EFAULT;
    const unsigned char *control = guest_memory_data(sockets->memory, msg->control);
    for (size_t at = 0; at + sizeof(GuestSocketControl) <= length;) {
        GuestSocketControl header;
        memcpy(&header, control + at, sizeof(header));
        if (header.length < sizeof(header) || header.length > length - at) return -LINUX_EINVAL;
        if (header.level != SOL_SOCKET_LINUX || header.type != SCM_RIGHTS_LINUX) return -LINUX_EOPNOTSUPP;
        size_t payload = (size_t)header.length - sizeof(header);
        if (payload % sizeof(int) || payload / sizeof(int) > RIGHTS_LIMIT - *count) return -LINUX_EINVAL;
        memcpy(fds + *count, control + at + sizeof(header), payload);
        *count += (unsigned)(payload / sizeof(int));
        at += ((size_t)header.length + 7) & ~(size_t)7;
    }
    for (unsigned i = 0; i < *count; ++i)
        if (!guest_fd_get(sockets->files, fds[i])) return -LINUX_EBADF;
    return 0;
}

static void emit_rights(const GuestSockets *sockets, GuestSocketMessage *msg, const UnixRight *rights,
                        unsigned count, unsigned fd_flags) {
    size_t header = sizeof(GuestSocketControl);
    uint64_t capacity = msg->control_length;
    msg->control_length = 0;
    if (!count) return;
    unsigned limit = 0;
    if (msg->control && capacity >= header) {
        uint64_t slots = (capacity - header) / sizeof(int);
        limit = slots < count ? (unsigned)slots : count;
    }
    int fds[RIGHTS_LIMIT];
    unsigned installed = 0;
    while (installed < limit) {
        int fd = import_right(sockets->files, &rights[installed], fd_flags);
        if (fd < 0) break;
        fds[installed++] = fd;
    }
    if (installed) {
        size_t used = header + installed * sizeof(int);
        GuestSocketControl out = {used, SOL_SOCKET_LINUX, SCM_RIGHTS_LINUX};
        unsigned char *base = guest_memory_data(sockets->memory, msg->control);
        memcpy(base, &out, header);
        memcpy(base + header, fds, installed * sizeof(int));
        uint64_t aligned = (used + 7) & ~(uint64_t)7;
        msg->control_length = aligned < capacity ? aligned : capacity;
    }
    if (installed != count) msg->flags |= LINUX_MSG_CTRUNC;
}

static int64_t send_message(const GuestSockets *sockets, UnixEnd *end, const GuestSocketMessage *msg,
                            const void *data, size_t size, unsigned flags, const KernelBlockHooks *hooks) {
    int fds[RIGHTS_LIMIT];
    unsigned count = 0;
    int error = parse_fds(sockets, msg, fds, &count);
    if (error || (!size && !end->pair->shared->packet)) return error;
    if (count) {
        error = start_escrow();
        if (error) return error;
    }
    UnixRight *rights = count ? malloc(count * sizeof(*rights)) : NULL;
    if (count && !rights) return -LINUX_ENOMEM;
    unsigned created = 0;
    while (created < count) {
        error = export_right(*guest_fd_get(sockets->files, fds[created]), &rights[created]);
        if (error) break;
        ++created;
    }
    int64_t result = error;
    if (!error) {
        for (;;) {
            result = send_data(end, data, size, rights, count);
            if (result != -LINUX_EAGAIN || (flags & LINUX_MSG_DONTWAIT) || (pair_get_flags(end) & KOPEN_NONBLOCK)) break;
            error = wait_for_io(end, 1, size, count, hooks);
            if (error) { result = error; break; }
        }
    }
    if (result < 0) while (created) drop_right(rights[--created]);
    free(rights);
    return result;
}

static void copy_iov(const GuestSockets *sockets, const GuestIOVec *vectors, size_t count,
                     unsigned char *bytes, size_t length, int write) {
    for (size_t i = 0; length && i < count; ++i) {
        size_t n = vectors[i].length < length ? (size_t)vectors[i].length : length;
        if (n) {
            void *guest = guest_memory_data(sockets->memory, vectors[i].base.value);
            if (write) memcpy(bytes, guest, n);
            else memcpy(guest, bytes, n);
        }
        bytes += n;
        length -= n;
    }
}

static int64_t data_only(UnixEnd *end, void *buffer, size_t length, int writing, unsigned flags) {
    if (writing) return send_data(end, buffer, length, NULL, 0);
    UnixRight *rights = NULL;
    unsigned count = 0, packet_size = 0;
    int64_t n = receive_data(end, buffer, length, 0, (flags & LINUX_MSG_PEEK) != 0,
                             &rights, &count, &packet_size);
    for (unsigned i = 0; i < count; ++i) drop_right(rights[i]);
    free(rights);
    return n >= 0 && (flags & LINUX_MSG_TRUNC) && packet_size > (uint64_t)n ? packet_size : n;
}

int64_t windows_unix_data(const GuestSockets *sockets, GuestFdResource resource, int writing,
                          const uint64_t args[6], const KernelBlockHooks *hooks) {
    UnixEnd *end = resource.metadata;
    uint64_t flags = args[3];
    unsigned allowed = LINUX_MSG_DONTWAIT | (writing ? LINUX_MSG_NOSIGNAL : LINUX_MSG_PEEK);
    if (!writing && end->pair->shared->packet) allowed |= LINUX_MSG_TRUNC;
    if (flags & ~((uint64_t)allowed)) return -LINUX_EOPNOTSUPP;
    if (writing && args[4]) return -LINUX_EISCONN;
    size_t length = args[2] < KERNEL_PIPE_CAP ? (size_t)args[2] : KERNEL_PIPE_CAP;
    for (;;) {
        if (!accessible(sockets, args[1], length, writing ? GUEST_READ : GUEST_WRITE) ||
            (!writing && args[4] && !accessible(sockets, args[5], sizeof(uint32_t), GUEST_WRITE)))
            return -LINUX_EFAULT;
        void *data = guest_memory_data(sockets->memory, args[1]);
        int64_t n = data_only(end, data, length, writing, (unsigned)flags);
        if (n >= 0 && !writing && args[4]) {
            const uint32_t size = 0;
            memcpy(guest_memory_data(sockets->memory, args[5]), &size, sizeof(size));
        }
        if (n != -LINUX_EAGAIN || (flags & LINUX_MSG_DONTWAIT) || (pair_get_flags(end) & KOPEN_NONBLOCK)) return n;
        int error = wait_for_io(end, writing, length, 0, hooks);
        if (error) return error;
    }
}

int64_t windows_unix_packet_vectors(const GuestSockets *sockets, GuestFdResource resource,
                                    const GuestIOVec *vectors, size_t count, int writing,
                                    const KernelBlockHooks *hooks) {
    size_t length = 0;
    for (size_t i = 0; i < count && length < KERNEL_PIPE_CAP; ++i) {
        size_t room = KERNEL_PIPE_CAP - length;
        length += vectors[i].length < room ? (size_t)vectors[i].length : room;
    }
    if (!length) return 0;
    unsigned char *data = malloc(length);
    if (!data) return -LINUX_ENOMEM;
    UnixEnd *end = resource.metadata;
    if (writing) copy_iov(sockets, vectors, count, data, length, 1);
    int64_t n;
    for (;;) {
        if (!writing) {
            size_t left = length;
            for (size_t i = 0; i < count && left; ++i) {
                size_t size = vectors[i].length < left ? (size_t)vectors[i].length : left;
                if (!accessible(sockets, vectors[i].base.value, size, GUEST_WRITE)) break;
                left -= size;
            }
            if (left) { n = -LINUX_EFAULT; break; }
        }
        n = data_only(end, data, length, writing, 0);
        if (n != -LINUX_EAGAIN || (pair_get_flags(end) & KOPEN_NONBLOCK)) break;
        int error = wait_for_io(end, writing, length, 0, hooks);
        if (error) { n = error; break; }
    }
    if (n > 0 && !writing) copy_iov(sockets, vectors, count, data, (size_t)n, 0);
    free(data);
    return n;
}

int64_t windows_unix_message(const GuestSockets *sockets, GuestFdResource resource, int writing,
                             uint64_t address, uint64_t flags, const KernelBlockHooks *hooks) {
    UnixEnd *end = resource.metadata;
    uint64_t allowed = LINUX_MSG_DONTWAIT | (writing ? LINUX_MSG_NOSIGNAL : LINUX_MSG_PEEK | LINUX_MSG_CMSG_CLOEXEC);
    if (!writing && end->pair->shared->packet) allowed |= LINUX_MSG_TRUNC;
    if (flags & ~allowed) return -LINUX_EOPNOTSUPP;
    GuestSocketMessage msg;
    if (!accessible(sockets, address, sizeof(msg), writing ? GUEST_READ : GUEST_READ | GUEST_WRITE))
        return -LINUX_EFAULT;
    memcpy(&msg, guest_memory_data(sockets->memory, address), sizeof(msg));
    if (msg.vector_count > MAX_IOV) return -LINUX_EMSGSIZE;
    GuestIOVec vectors[MAX_IOV];
    size_t vector_bytes = (size_t)msg.vector_count * sizeof(*vectors);
    if (!accessible(sockets, msg.vectors, vector_bytes, GUEST_READ)) return -LINUX_EFAULT;
    if (vector_bytes) memcpy(vectors, guest_memory_data(sockets->memory, msg.vectors), vector_bytes);
    size_t size = 0;
    for (size_t i = 0; i < msg.vector_count && size < KERNEL_PIPE_CAP; ++i) {
        size_t available = KERNEL_PIPE_CAP - size;
        size_t len = vectors[i].length < available ? (size_t)vectors[i].length : available;
        if (!accessible(sockets, vectors[i].base.value, len, writing ? GUEST_READ : GUEST_WRITE))
            return -LINUX_EFAULT;
        size += len;
    }
    unsigned char *data = size ? malloc(size) : NULL;
    if (size && !data) return -LINUX_ENOMEM;
    int64_t result;
    if (writing) {
        copy_iov(sockets, vectors, (size_t)msg.vector_count, data, size, 1);
        result = send_message(sockets, end, &msg, data, size, (unsigned)flags, hooks);
    } else {
        size_t control_size = sizeof(GuestSocketControl) + RIGHTS_LIMIT * sizeof(int) + 7;
        if (msg.control_length < control_size) control_size = (size_t)msg.control_length;
        UnixRight *rights = NULL;
        unsigned count = 0;
        unsigned packet_length = 0;
        for (;;) {
            if (msg.control && !accessible(sockets, msg.control, control_size, GUEST_WRITE)) {
                result = -LINUX_EFAULT;
                break;
            }
            result = receive_data(end, data, size, 1, (flags & LINUX_MSG_PEEK) != 0, &rights, &count, &packet_length);
            if (result != -LINUX_EAGAIN || (flags & LINUX_MSG_DONTWAIT) || (pair_get_flags(end) & KOPEN_NONBLOCK)) break;
            int error = wait_for_io(end, 0, size, 0, hooks);
            if (error) { result = error; break; }
            if (!accessible(sockets, address, sizeof(msg), GUEST_WRITE)) { result = -LINUX_EFAULT; break; }
            size_t left = size;
            for (size_t i = 0; i < msg.vector_count && left; ++i) {
                size_t n = vectors[i].length < left ? (size_t)vectors[i].length : left;
                if (!accessible(sockets, vectors[i].base.value, n, GUEST_WRITE)) break;
                left -= n;
            }
            if (left) { result = -LINUX_EFAULT; break; }
        }
        if (result >= 0) {
            copy_iov(sockets, vectors, (size_t)msg.vector_count, data, (size_t)result, 0);
            msg.flags = packet_length > (size_t)result ? LINUX_MSG_TRUNC : 0;
            msg.name_length = 0;
            emit_rights(sockets, &msg, rights, count, (flags & LINUX_MSG_CMSG_CLOEXEC) ? GUEST_FD_CLOEXEC : 0);
            memcpy(guest_memory_data(sockets->memory, address), &msg, sizeof(msg));
            if (msg.flags & flags & LINUX_MSG_TRUNC) result = packet_length;
        }
        for (unsigned i = 0; i < count; ++i) drop_right(rights[i]);
        free(rights);
    }
    free(data);
    return result;
}
