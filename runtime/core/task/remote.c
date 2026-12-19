// Requests to another process of the instance (core/task/remote.h).

#include "core/task/remote.h"

#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/instance/instance.h"
#include "core/mm/mm.h"
#include "core/task/ptrace.h"
#include "core/task/seccomp.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { LINUX_UIO_MAXIOV = 1024 };

int64_t kernel_remote_call(KernelTask *task, KernelRemoteRequest *request, const void *input, void *output,
                           size_t capacity) {
    KernelProcessTable *table = kernel_process_table(task->process);
    if (!table || request->size > KERNEL_TRANSFER_BLOCK) return table ? -LINUX_EINVAL : -LINUX_ENOSYS;
    unsigned char *block = kernel_ptable_remote_block(table, task->tid);
    if (!block) return -LINUX_ENOSYS;
    // The block is this thread's while it has no request out: it fills it, the answerer writes it
    // under the table's lock (kernel_ptable_remote_answer), and it reads what came back.
    const Instance *instance = task->process->instance;
    if (instance && instance->commit_reserved && instance->commit_reserved(block, KERNEL_TRANSFER_BLOCK))
        return -LINUX_ENOMEM;
    if (request->size) memcpy(block, input, (size_t)request->size);
    int64_t result = kernel_ptable_remote_call(table, task, task->tid, request);
    if (result >= 0 && output) {
        size_t size = request->size < capacity ? (size_t)request->size : capacity;
        memcpy(output, block, size);
    }
    return result;
}

// ---- Memory, wherever it is ---------------------------------------------------------------------

// What Linux's mprotect(2) takes for a region's permissions.
static uint64_t protection_of(unsigned permissions) {
    return (permissions & GUEST_READ ? 1u : 0) | (permissions & GUEST_WRITE ? 2u : 0) |
           (permissions & GUEST_EXEC ? 4u : 0);
}

// As much of [address, address + size) of `memory` as the guest may read (or `write`), to
// or from `buffer`: the bytes moved.
static size_t move_plain(const GuestMemory *memory, uint64_t address, unsigned char *buffer, size_t size, int write) {
    size = guest_memory_prefix(memory, (GuestAddress){address}, size, write ? GUEST_WRITE : GUEST_READ);
    if (write) return guest_copy_out_prefix(memory, (GuestAddress){address}, buffer, size);
    return size && guest_copy_in(memory, address, buffer, size) ? 0 : size;
}

// [address, address + size) of `task`'s process to or from `buffer`, up to the first byte that
// cannot be: the bytes moved. Without `force`, what the guest may read or write. With it, as
// Linux's access_process_vm with FOLL_FORCE (a debugger: ptrace, /proc/PID/mem): a mapped page the
// guest may not read (PROT_NONE) or write (its code) is read or written all the same. Such a page
// is given the access through the worker's mprotect(2) for the copy, and its protection put back,
// with the address space locked for writing meanwhile, so that no other thread sees the change; a
// page that cannot be given it (a shared mapping of a file opened read-only, for a write) stops it.
// `task` is the thread whose call it is, or a stand-in of its process (the relay), as HostMem.protect
// allows (core/host.h).
static size_t move_memory(KernelTask *task, uint64_t address, unsigned char *buffer, size_t size, int write,
                          int force) {
    const GuestMemory *memory = task->process->memory;
    size_t done = move_plain(memory, address, buffer, size, write);
    const Host *host = task->process->host;
    const HostMem *mem = host ? host->mem : NULL;
    if (!force || done == size || !mem || !mem->protect || !memory->page_size) return done;
    unsigned required = write ? GUEST_WRITE : GUEST_READ;
    unsigned held = kernel_lock_widen(task, KSYS_LOCK_ALL);
    uint64_t page_mask = (uint64_t)memory->page_size - 1;
    while (done < size) {
        uint64_t at = address + done, page = at & ~page_mask;
        size_t count = (size_t)(page + memory->page_size - at), index;
        if (count > size - done) count = size - done;
        if (!mm_find_region(memory, at, &index)) break;
        unsigned permissions = guest_region_at(memory, index)->permissions;
        size_t moved;
        if (permissions & required) {
            moved = move_plain(memory, at, buffer + done, count, write);
        } else {
            if (mem->protect(task, page, memory->page_size, protection_of(permissions | required))) break;
            moved = move_plain(memory, at, buffer + done, count, write);
            mem->protect(task, page, memory->page_size, protection_of(permissions));
        }
        done += moved;
        if (moved != count) break;
    }
    kernel_lock_narrow(task, held);
    return done;
}

// One request's worth, at most a transfer block, of process `pid`'s memory.
static int64_t remote_memory(KernelTask *task, int32_t pid, uint32_t space, unsigned op, uint64_t address,
                             void *buffer, size_t size) {
    KernelRemoteRequest request = {.answerer = KERNEL_REMOTE_MEMORY, .op = op, .target = pid, .space = space,
                                   .address = address, .length = size};
    if (op == KERNEL_REMOTE_READ || op == KERNEL_REMOTE_FORCE_READ)
        return kernel_remote_call(task, &request, NULL, buffer, size);
    request.size = size;
    return kernel_remote_call(task, &request, buffer, NULL, 0);
}

static int64_t transfer(KernelTask *task, int32_t pid, uint32_t space, uint64_t address, unsigned char *buffer,
                        size_t size, unsigned op) {
    if (pid == task->process->pid) {
        // Its own memory, without asking anyone, if it is still the space asked about.
        KernelProcessTable *table = kernel_process_table(task->process);
        uint64_t identity;
        uint32_t now;
        if (space && (!table || kernel_ptable_space(table, pid, &identity, &now) || now != space))
            return -LINUX_ESRCH;
        return (int64_t)move_memory(task, address, buffer, size, op == KERNEL_REMOTE_WRITE || op == KERNEL_REMOTE_FORCE_WRITE,
                                    op == KERNEL_REMOTE_FORCE_READ || op == KERNEL_REMOTE_FORCE_WRITE);
    }
    size_t done = 0;
    while (done < size) {
        size_t piece = size - done < KERNEL_TRANSFER_BLOCK ? size - done : KERNEL_TRANSFER_BLOCK;
        int64_t result = remote_memory(task, pid, space, op, address + done, buffer + done, piece);
        if (result < 0) return done ? (int64_t)done : result;
        done += (size_t)result;
        if ((size_t)result < piece) break;
    }
    return (int64_t)done;
}

int64_t kernel_remote_read(KernelTask *task, int32_t pid, uint32_t space, uint64_t address, void *buffer,
                           size_t size, int force) {
    return transfer(task, pid, space, address, buffer, size, force ? KERNEL_REMOTE_FORCE_READ : KERNEL_REMOTE_READ);
}

int64_t kernel_remote_write(KernelTask *task, int32_t pid, uint32_t space, uint64_t address, const void *buffer,
                            size_t size, int force) {
    return transfer(task, pid, space, address, (unsigned char *)(uintptr_t)buffer, size,
                    force ? KERNEL_REMOTE_FORCE_WRITE : KERNEL_REMOTE_WRITE);
}

int64_t kernel_remote_fd_link(KernelTask *task, int32_t pid, int fd, char *out, size_t capacity) {
    if (!task || fd < 0 || !out || !capacity) return -LINUX_EINVAL;
    size_t cap = capacity < KERNEL_TRANSFER_BLOCK ? capacity : KERNEL_TRANSFER_BLOCK;
    KernelRemoteRequest request = {.answerer = KERNEL_REMOTE_MEMORY, .op = KERNEL_REMOTE_FD_LINK,
                                   .target = pid, .address = (uint64_t)(unsigned)fd, .length = cap};
    int64_t r = kernel_remote_call(task, &request, NULL, out, cap);
    if (r < 0) return r;
    out[cap - 1] = 0;
    return r;
}

static KernelMmAreas areas_of(const GuestMemory *memory) {
    return memory ? (KernelMmAreas){memory->arg_start, memory->arg_end, memory->env_start, memory->env_end}
                  : (KernelMmAreas){0};
}

int kernel_remote_mm_areas(KernelTask *task, int32_t pid, KernelMmAreas *out) {
    *out = (KernelMmAreas){0};
    if (!task || !task->process) return -LINUX_ESRCH;
    if (pid == task->process->pid) {
        *out = areas_of(task->process->memory);
        return 0;
    }
    KernelRemoteRequest request = {.answerer = KERNEL_REMOTE_MEMORY, .op = KERNEL_REMOTE_MM_AREAS, .target = pid,
                                   .length = sizeof(*out)};
    int64_t result = kernel_remote_call(task, &request, NULL, out, sizeof(*out));
    if (result >= 0 && request.size != sizeof(*out)) *out = (KernelMmAreas){0};
    return result < 0 ? (int)result : 0;
}

int64_t kernel_remote_fd_list(KernelTask *task, int32_t pid, int32_t *fds, size_t max_fds) {
    if (!task || !fds || !max_fds) return -LINUX_EINVAL;
    size_t cap = max_fds * sizeof(int32_t);
    if (cap > KERNEL_TRANSFER_BLOCK) cap = (KERNEL_TRANSFER_BLOCK / sizeof(int32_t)) * sizeof(int32_t);
    KernelRemoteRequest request = {.answerer = KERNEL_REMOTE_MEMORY, .op = KERNEL_REMOTE_FD_LIST,
                                   .target = pid, .length = cap};
    return kernel_remote_call(task, &request, NULL, fds, cap);
}

// ---- What /proc/PID shows of a process -----------------------------------------------------------

static void memory_sizes(const GuestMemory *memory, uint64_t *size, uint64_t *locked) {
    *size = *locked = 0;
    if (!memory) return;
    *size = memory->stack.size;
    for (size_t m = 0; m < memory->region_count; ++m) {
        const GuestRegion *region = guest_region_at(memory, m);
        *size += region->size;
        if (region->permissions & GUEST_LOCKED) *locked += region->size;
    }
}

// Of thread `thread`, under its process's SIGNAL locks (or by the thread itself).
static void status_of(const KernelTask *thread, KernelTaskStatus *out) {
    *out = (KernelTaskStatus){.umask = UINT32_MAX};
    kernel_signal_status(thread, &out->signals);
    const KernelProcess *process = thread->process;
    if (process->files) out->umask = kernel_files_umask(process->files);
    memory_sizes(process->memory, &out->vm_size, &out->vm_locked);
    out->seccomp = (uint32_t)kernel_seccomp_mode(thread);
    out->seccomp_filters = kernel_seccomp_filters(thread);
}

int kernel_remote_task_status(KernelTask *task, int32_t pid, int32_t tid, KernelTaskStatus *out) {
    *out = (KernelTaskStatus){.umask = UINT32_MAX};
    if (!task || !task->process) return -LINUX_ESRCH;
    if (pid == task->process->pid) {
        if (tid != task->tid) {
            // Another thread of its own: the SIGNAL locks keep the thread list (they come after
            // whatever a system call that opens a file holds).
            kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
            KernelTask *thread = kernel_signal_thread(task->process, tid);
            if (!thread) return -LINUX_ESRCH;
            status_of(thread, out);
        } else {
            status_of(task, out);
        }
        return 0;
    }
    KernelRemoteRequest request = {.answerer = KERNEL_REMOTE_MEMORY, .op = KERNEL_REMOTE_STATUS, .target = pid,
                                   .address = (uint64_t)(uint32_t)tid, .length = sizeof(*out)};
    int64_t result = kernel_remote_call(task, &request, NULL, out, sizeof(*out));
    if (result >= 0 && request.size != sizeof(*out)) return -LINUX_ESRCH;
    return result < 0 ? (int)result : 0;
}

// Appends the record of `region` to [out + *used, out + capacity): 0 when it does not fit whole.
static int put_map(KernelFiles *files, const GuestRegion *region, int stack, unsigned char *out, size_t capacity,
                   size_t *used) {
    KernelMapRecord record = {.start = region->start.value, .end = region->start.value + region->size,
                              .offset = region->mapping.offset, .dev = region->mapping.dev,
                              .ino = region->mapping.ino,
                              .permissions = region->permissions & (GUEST_READ | GUEST_WRITE | GUEST_EXEC |
                                                                    GUEST_SHARED),
                              .flags = stack && !region->mapping.file ? KERNEL_MAP_STACK : 0};
    char name[KERNEL_PATH_MAX];
    if (region->mapping.file) {
        // Named as its descriptor would be (/proc/PID/fd's links).
        const GuestFdResource *resource = guest_file_resource(region->mapping.file);
        int error = files ? kernel_files_describe_file(files, resource, name, sizeof(name)) : -LINUX_ENOENT;
        if (error && resource->ops && resource->ops->describe)
            error = resource->ops->describe(resource->metadata, name, sizeof(name));
        if (!error) {
            size_t length = strnlen(name, sizeof(name) - 1);
            record.flags |= KERNEL_MAP_NAMED;
            record.name_length = (uint16_t)length;
        }
    }
    size_t size = kernel_map_record_size(&record);
    if (capacity - *used < size) return 0;
    memset(out + *used, 0, size);
    memcpy(out + *used, &record, sizeof(record));
    memcpy(out + *used + sizeof(record), name, record.name_length);
    *used += size;
    return 1;
}

// The records of `process`'s mappings from `cursor` on, in address order, as /proc/PID/maps lists
// them: its stack among its regions, and the region the main thread's stack started in named so;
// KERNEL_MAP_END after the last. Under its address space's read lock.
static size_t encode_maps(KernelProcess *process, uint64_t cursor, unsigned char *out, size_t capacity) {
    const GuestMemory *memory = process->memory;
    size_t used = 0;
    if (!memory) return 0;
    GuestRegion stack = memory->stack;
    for (const GuestRegion *r = guest_region_next(memory, NULL);; r = guest_region_next(memory, r)) {
        if (stack.size && (!r || stack.start.value < r->start.value)) {
            if (stack.start.value >= cursor && !put_map(process->files, &stack, 1, out, capacity, &used)) return used;
            stack.size = 0;
        }
        if (!r) break;
        if (r->start.value < cursor) continue;
        int main_stack = memory->start_stack.value - r->start.value < r->size;
        if (!put_map(process->files, r, main_stack, out, capacity, &used)) return used;
    }
    KernelMapRecord end = {.flags = KERNEL_MAP_END};
    if (capacity - used >= sizeof(end)) {
        memcpy(out + used, &end, sizeof(end));
        used += sizeof(end);
    }
    return used;
}

int64_t kernel_remote_maps(KernelTask *task, int32_t pid, uint64_t cursor, void *out, size_t capacity) {
    if (!task || !task->process) return -LINUX_ESRCH;
    capacity &= ~(size_t)7;
    if (pid == task->process->pid) return (int64_t)encode_maps(task->process, cursor, out, capacity);
    if (capacity > KERNEL_TRANSFER_BLOCK) capacity = KERNEL_TRANSFER_BLOCK;
    KernelRemoteRequest request = {.answerer = KERNEL_REMOTE_MEMORY, .op = KERNEL_REMOTE_MAPS, .target = pid,
                                   .address = cursor, .length = capacity};
    return kernel_remote_call(task, &request, NULL, out, capacity);
}

// ---- The relay ----------------------------------------------------------------------------------

// The requests for the memory of process `pid`, which is the relay's: its own, or a vfork child's
// that runs in it.
static void serve_for(KernelProcessTable *table, KernelTask *relay, int64_t host, KernelProcess *process,
                      unsigned char *bytes) {
    KernelRemoteRequest request;
    uint32_t slot;
    while (kernel_ptable_remote_take(table, KERNEL_REMOTE_MEMORY, host, process->pid, &request, &slot, bytes,
                                     KERNEL_TRANSFER_BLOCK)) {
        int64_t result = -LINUX_EINVAL;
        size_t out = 0;
        if (request.op == KERNEL_REMOTE_TRAP) result = kernel_signal_trap(process, (int32_t)request.address);
        int read = request.op == KERNEL_REMOTE_READ || request.op == KERNEL_REMOTE_FORCE_READ;
        int write = request.op == KERNEL_REMOTE_WRITE || request.op == KERNEL_REMOTE_FORCE_WRITE;
        int force = request.op == KERNEL_REMOTE_FORCE_READ || request.op == KERNEL_REMOTE_FORCE_WRITE;
        if (read && request.length <= KERNEL_TRANSFER_BLOCK) {
            out = move_memory(relay, request.address, bytes, (size_t)request.length, 0, force);
            result = (int64_t)out;
        } else if (write && request.length == request.size) {
            result = (int64_t)move_memory(relay, request.address, bytes, (size_t)request.size, 1, force);
        } else if (request.op == KERNEL_REMOTE_FD_LINK) {
            int fd = (int)request.address;
            GuestFileDescription *file = (fd >= 0 && process->files && process->files->table)
                                             ? guest_fd_acquire(process->files->table, fd)
                                             : NULL;
            if (!file) {
                result = -LINUX_ENOENT;
            } else {
                const GuestFdResource *res = guest_file_resource(file);
                int err = kernel_files_describe_file(process->files, res, (char *)bytes, KERNEL_TRANSFER_BLOCK);
                if (err && res->ops && res->ops->describe)
                    err = res->ops->describe(res->metadata, (char *)bytes, KERNEL_TRANSFER_BLOCK);
                if (err) snprintf((char *)bytes, KERNEL_TRANSFER_BLOCK, "anon_inode:[fd-%d]", fd);
                guest_file_release(file);
                out = strlen((char *)bytes) + 1;
                result = (int64_t)(out - 1);
            }
        } else if (request.op == KERNEL_REMOTE_MM_AREAS) {
            KernelMmAreas areas = areas_of(process->memory);
            memcpy(bytes, &areas, sizeof(areas));
            out = sizeof(areas);
            result = 0;
        } else if (request.op == KERNEL_REMOTE_STATUS) {
            KernelTask *thread = kernel_signal_thread(process, (int32_t)request.address);
            if (!thread) {
                result = -LINUX_ESRCH;
            } else {
                KernelTaskStatus status;
                status_of(thread, &status);
                memcpy(bytes, &status, sizeof(status));
                out = sizeof(status);
                result = 0;
            }
        } else if (request.op == KERNEL_REMOTE_MAPS) {
            size_t capacity = request.length < KERNEL_TRANSFER_BLOCK ? (size_t)request.length : KERNEL_TRANSFER_BLOCK;
            out = encode_maps(process, request.address, bytes, capacity & ~(size_t)7);
            result = (int64_t)out;
        } else if (request.op == KERNEL_REMOTE_FD_LIST) {
            size_t max_n = KERNEL_TRANSFER_BLOCK / sizeof(int32_t);
            int32_t *dst = (int32_t *)bytes;
            size_t n = 0;
            if (process->files && process->files->table) {
                for (int fd = guest_fd_next(process->files->table, 0); fd >= 0 && n < max_n;
                     fd = guest_fd_next(process->files->table, fd + 1))
                    dst[n++] = fd;
            }
            out = n * sizeof(int32_t);
            result = (int64_t)n;
        }
        kernel_ptable_remote_answer(table, slot, &request, result, bytes, out);
    }
}

// Each process of `process`'s memory: it and its vfork children, theirs in turn. Under the relay's
// SIGNAL locks, which keep the list.
static void serve_memory(KernelProcessTable *table, KernelTask *relay, int64_t host, KernelProcess *process,
                         unsigned char *bytes) {
    serve_for(table, relay, host, process, bytes);
    for (KernelProcess *child = process->vfork_first; child; child = child->vfork_next)
        serve_memory(table, relay, host, child, bytes);
}

// The relay answers for its process's memory alone: a host process may run several guest processes,
// each in a memory of its own (refactor/22-single-process.md, section 15), and a request for one of
// them is that one's relay's.
void kernel_remote_serve(KernelProcess *process, KernelTask *relay) {
    KernelProcessTable *table = kernel_process_table(process);
    if (!table || !kernel_ptable_remote_waiting(table)) return;
    KernelPidRecord self;
    if (kernel_ptable_get(table, process->pid, &self) || !self.host) return;
    unsigned char *bytes = malloc(KERNEL_TRANSFER_BLOCK);
    if (!bytes) return;
    serve_memory(table, relay, self.host, process, bytes);
    free(bytes);
}

// ---- process_vm_readv, process_vm_writev --------------------------------------------------------

typedef struct {
    uint64_t base, length;
} Iov;

// The guest's iovec array at `address`, `count` of them, in a new array: 0, or -EINVAL (too many,
// or a total past SSIZE_MAX), -EFAULT, -ENOMEM.
static int read_iovs(const GuestMemory *memory, uint64_t address, uint64_t count, Iov **out, uint64_t *total) {
    *out = NULL;
    if (count > LINUX_UIO_MAXIOV) return -LINUX_EINVAL;
    if (!count) return 0;
    Iov *iovs = malloc((size_t)count * sizeof(Iov));
    if (!iovs) return -LINUX_ENOMEM;
    if (guest_copy_in(memory, address, iovs, (size_t)count * sizeof(Iov))) {
        free(iovs);
        return -LINUX_EFAULT;
    }
    uint64_t sum = 0;
    for (uint64_t index = 0; index < count; ++index) {
        if (iovs[index].length > (uint64_t)INT64_MAX - sum) {
            free(iovs);
            return -LINUX_EINVAL;
        }
        sum += iovs[index].length;
    }
    if (total) *total = sum;
    *out = iovs;
    return 0;
}

int64_t kernel_sys_process_vm(KernelTask *task, const uint64_t args[6], int write) {
    KernelProcessTable *table = kernel_process_table(task->process);
    const GuestMemory *memory = task->process->memory;
    int64_t pid = (int64_t)args[0];
    if (args[5]) return -LINUX_EINVAL; // flags
    Iov *local = NULL, *remote = NULL;
    uint64_t local_total = 0;
    int error = read_iovs(memory, args[1], args[2], &local, &local_total);
    if (!error) error = read_iovs(memory, args[3], args[4], &remote, NULL);
    if (error || !args[2] || !args[4]) {
        free(local);
        free(remote);
        return error;
    }
    // The target, and the right to its memory: as Linux's mm_access, PTRACE_MODE_ATTACH_REALCREDS
    // for any process but the caller's own.
    int32_t target = table && (int32_t)pid > 0 ? kernel_ptable_pid_resolve(table, task->process->pid, (int32_t)pid)
                                               : -LINUX_ESRCH;
    KernelPidRecord thread;
    if (target <= 0 || kernel_ptable_get(table, target, &thread)) error = -LINUX_ESRCH;
    if (!error && thread.tgid != task->process->pid) error = kernel_ptrace_may_access(task, target, KERNEL_PTRACE_REALCREDS);
    if (!error && thread.tgid != target) target = thread.tgid; // a thread names its process
    unsigned char *buffer = error ? NULL : malloc(KERNEL_TRANSFER_BLOCK);
    if (!error && !buffer) error = -LINUX_ENOMEM;
    // Remote piece by remote piece, through `buffer`, local piece by local piece: what is done is
    // what goes back, up to the first byte that could not be.
    uint64_t done = 0, local_index = 0, local_offset = 0;
    int stop = error != 0;
    for (uint64_t index = 0; !stop && index < args[4]; ++index) {
        uint64_t offset = 0;
        while (!stop && offset < remote[index].length && done < local_total) {
            while (local_index < args[2] && local_offset == local[local_index].length) {
                ++local_index;
                local_offset = 0;
            }
            uint64_t room = local[local_index].length - local_offset, left = remote[index].length - offset;
            size_t piece = (size_t)(room < left ? room : left);
            if (piece > KERNEL_TRANSFER_BLOCK) piece = KERNEL_TRANSFER_BLOCK;
            uint64_t here = local[local_index].base + local_offset, there = remote[index].base + offset;
            int64_t moved;
            if (write) {
                moved = guest_copy_in(memory, here, buffer, piece) ? -LINUX_EFAULT
                                                                   : kernel_remote_write(task, target, 0, there, buffer, piece, 0);
            } else {
                moved = kernel_remote_read(task, target, 0, there, buffer, piece, 0);
                if (moved > 0 && guest_copy_out(memory, here, buffer, (size_t)moved)) moved = -LINUX_EFAULT;
            }
            if (moved < 0) {
                if (!done) error = (int)moved == -LINUX_EINTR ? -LINUX_ERESTARTNOINTR : (int)moved;
                stop = 1;
                break;
            }
            done += (uint64_t)moved;
            offset += (uint64_t)moved;
            local_offset += (uint64_t)moved;
            if ((size_t)moved < piece) {
                if (!done) error = -LINUX_EFAULT;
                stop = 1;
            }
        }
    }
    free(buffer);
    free(local);
    free(remote);
    return done ? (int64_t)done : error;
}
