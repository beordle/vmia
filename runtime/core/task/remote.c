// Requests to another process of the instance (core/task/remote.h).

#include "core/task/remote.h"
#include "core/task/memory_usage.h"

#include "core/linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/host_sync.h"
#include "core/instance/instance.h"
#include "core/mm/mm.h"
#include "core/task/ptrace.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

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
        unsigned permissions = memory->regions[index].permissions;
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

static int resident_fresh(const KernelPidRecord *p) {
    int64_t now = host_clock_monotonic_ns();
    return p->resident_at_ns > 0 && now >= p->resident_at_ns && now - p->resident_at_ns < 1000000000;
}

// Capture both fields under the same address-space lock. A mapping change
// after the reply may invalidate the shared cache before the reader resumes.
typedef struct { uint64_t mapped, resident; } ResidentSample;

// Only the owner can translate all of its guest mappings. Both the local open
// and the relay hold the memory read lock. Never scan under the shared table lock.
static int sample_resident(KernelProcess *process, uint64_t identity, ResidentSample *sample) {
    KernelProcessTable *table = kernel_process_table(process);
    const HostMem *mem = process->host ? process->host->mem : NULL;
    if (!mem || !mem->resident || !process->memory) return -LINUX_ENOSYS;
    KernelPidRecord current;
    kernel_mutex_lock(&process->locks.resident);
    int result = kernel_ptable_get(table, process->pid, &current);
    if (!result && current.identity != identity) result = -LINUX_ESRCH;
    if (!result && !resident_fresh(&current)) {
        int64_t bytes = mem->resident(process->memory, current.mapped_bytes, NULL);
        if (bytes < 0) result = (int)bytes;
        else {
            current.resident_bytes = (uint64_t)bytes;
            result = kernel_ptable_resident(table, process->pid, identity, current.resident_bytes,
                                            host_clock_monotonic_ns());
        }
    }
    if (!result) *sample = (ResidentSample){current.mapped_bytes, current.resident_bytes};
    kernel_mutex_unlock(&process->locks.resident);
    return result;
}

int kernel_remote_resident(KernelTask *task, KernelPidRecord *process) {
    const Host *host = task->process->host;
    if (!host || !host->mem || !host->mem->resident || !process->mapped_bytes ||
        process->state == KERNEL_PID_ZOMBIE || (process->flags & KERNEL_PID_HOST_GONE) ||
        resident_fresh(process)) return 0;
    ResidentSample sample;
    uint64_t identity = process->identity;
    int32_t pid = process->id;
    int64_t result;
    if (pid == task->process->pid) {
        result = sample_resident(task->process, identity, &sample);
    } else {
        KernelRemoteRequest request = {.answerer = KERNEL_REMOTE_MEMORY, .op = KERNEL_REMOTE_RESIDENT,
                                       .target = pid, .address = identity};
        result = kernel_remote_call(task, &request, NULL, &sample, sizeof(sample));
        if (!result && request.size != sizeof(sample)) return -LINUX_EIO;
    }
    if (result) return result < 0 ? (int)result : -LINUX_EIO;
    if (sample.resident > sample.mapped) return -LINUX_EIO;
    process->mapped_bytes = sample.mapped;
    process->resident_bytes = sample.resident;
    return 0;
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
        if (request.op == KERNEL_REMOTE_USAGE)
            result = kernel_memory_report(process, request.address, request.length, bytes, &out);
        if (request.op == KERNEL_REMOTE_RESIDENT) {
            ResidentSample sample;
            result = sample_resident(process, request.address, &sample);
            if (!result) {
                out = sizeof(sample);
                memcpy(bytes, &sample, out);
            }
        }
        if (request.op == KERNEL_REMOTE_TRAP) result = kernel_signal_trap(process, (int32_t)request.address);
        int read = request.op == KERNEL_REMOTE_READ || request.op == KERNEL_REMOTE_FORCE_READ;
        int write = request.op == KERNEL_REMOTE_WRITE || request.op == KERNEL_REMOTE_FORCE_WRITE;
        int force = request.op == KERNEL_REMOTE_FORCE_READ || request.op == KERNEL_REMOTE_FORCE_WRITE;
        if (read && request.length <= KERNEL_TRANSFER_BLOCK) {
            out = move_memory(relay, request.address, bytes, (size_t)request.length, 0, force);
            result = (int64_t)out;
        } else if (write && request.length == request.size) {
            result = (int64_t)move_memory(relay, request.address, bytes, (size_t)request.size, 1, force);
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
