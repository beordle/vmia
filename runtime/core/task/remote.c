// Requests to another process of the instance (core/task/remote.h).

#include "core/task/remote.h"

#include "core/errno_map.h"
#include "core/event/kernel_lock.h"
#include "core/instance/instance.h"
#include "core/mm/mm.h"
#include "core/task/ptrace.h"
#include "core/task/sys_process.h"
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

// The readable prefix of [address, address + size) of `task`'s process into `out`: the bytes read.
static size_t read_memory(KernelTask *task, uint64_t address, void *out, size_t size) {
    const GuestMemory *memory = task->process->memory;
    size = guest_memory_prefix(memory, (GuestAddress){address}, size, GUEST_READ);
    return size && guest_copy_in(memory, address, out, size) ? 0 : size;
}

// `data` into [address, address + size) of `task`'s process, up to the first byte it cannot write:
// the bytes written. Without `force`, what the guest may write. With it, as Linux's
// access_process_vm with FOLL_FORCE (a debugger's breakpoint, /proc/PID/mem): a mapped page the guest
// may not write (its code) takes the store all the same. Such a page is made writable for the
// store through the worker's mprotect(2), and its protection put back, with the address space
// locked for writing meanwhile, so that no other thread sees it writable; a page that cannot be made
// writable (a shared mapping of a file opened read-only) stops it. `task` is the thread whose call
// it is, or a stand-in of its process (the relay), as GUEST_MPROTECT allows (core/guest.h).
static size_t write_memory(KernelTask *task, uint64_t address, const unsigned char *data, size_t size, int force) {
    const GuestMemory *memory = task->process->memory;
    size_t done = guest_memory_prefix(memory, (GuestAddress){address}, size, GUEST_WRITE);
    done = guest_copy_out_prefix(memory, (GuestAddress){address}, data, done);
    const GuestHost *host = task->process->guest_host;
    if (!force || done == size || !host || !host->operation || !memory->page_size) return done;
    unsigned held = kernel_lock_widen(task, KSYS_LOCK_ALL);
    uint64_t page_mask = (uint64_t)memory->page_size - 1;
    while (done < size) {
        uint64_t at = address + done, page = at & ~page_mask;
        size_t count = (size_t)(page + memory->page_size - at), index;
        if (count > size - done) count = size - done;
        if (!mm_find_region(memory, at, &index)) break;
        unsigned permissions = memory->regions[index].permissions;
        size_t written;
        if (permissions & GUEST_WRITE) {
            written = guest_copy_out_prefix(memory, (GuestAddress){at}, data + done, count);
        } else {
            uint64_t args[6] = {page, memory->page_size, protection_of(permissions | GUEST_WRITE)};
            if (host->operation(task, GUEST_MPROTECT, args)) break;
            written = guest_copy_out_prefix(memory, (GuestAddress){at}, data + done, count);
            args[2] = protection_of(permissions);
            host->operation(task, GUEST_MPROTECT, args);
        }
        done += written;
        if (written != count) break;
    }
    kernel_lock_narrow(task, held);
    return done;
}

// One request's worth, at most a transfer block, of process `pid`'s memory.
static int64_t remote_memory(KernelTask *task, int32_t pid, uint32_t space, unsigned op, uint64_t address,
                             void *buffer, size_t size) {
    KernelRemoteRequest request = {.answerer = KERNEL_REMOTE_MEMORY, .op = op, .target = pid, .space = space,
                                   .address = address, .length = size};
    if (op == KERNEL_REMOTE_READ) return kernel_remote_call(task, &request, NULL, buffer, size);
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
        if (op == KERNEL_REMOTE_READ) return (int64_t)read_memory(task, address, buffer, size);
        return (int64_t)write_memory(task, address, buffer, size, op == KERNEL_REMOTE_FORCE_WRITE);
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
                           size_t size) {
    return transfer(task, pid, space, address, buffer, size, KERNEL_REMOTE_READ);
}

int64_t kernel_remote_write(KernelTask *task, int32_t pid, uint32_t space, uint64_t address, const void *buffer,
                            size_t size, int force) {
    return transfer(task, pid, space, address, (unsigned char *)(uintptr_t)buffer, size,
                    force ? KERNEL_REMOTE_FORCE_WRITE : KERNEL_REMOTE_WRITE);
}

// ---- The relay ----------------------------------------------------------------------------------

void kernel_remote_serve(KernelProcess *process, KernelTask *relay) {
    KernelProcessTable *table = kernel_process_table(process);
    if (!table || !kernel_ptable_remote_waiting(table)) return;
    KernelPidRecord self;
    if (kernel_ptable_get(table, process->pid, &self) || !self.host) return;
    unsigned char *bytes = malloc(KERNEL_TRANSFER_BLOCK);
    if (!bytes) return;
    KernelRemoteRequest request;
    uint32_t slot;
    while (kernel_ptable_remote_take(table, KERNEL_REMOTE_MEMORY, self.host, 0, &request, &slot, bytes,
                                     KERNEL_TRANSFER_BLOCK)) {
        int64_t result = -LINUX_EINVAL;
        size_t out = 0;
        if (request.op == KERNEL_REMOTE_READ && request.length <= KERNEL_TRANSFER_BLOCK) {
            out = read_memory(relay, request.address, bytes, (size_t)request.length);
            result = (int64_t)out;
        } else if ((request.op == KERNEL_REMOTE_WRITE || request.op == KERNEL_REMOTE_FORCE_WRITE) &&
                   request.length == request.size) {
            result = (int64_t)write_memory(relay, request.address, bytes, (size_t)request.size,
                                           request.op == KERNEL_REMOTE_FORCE_WRITE);
        }
        kernel_ptable_remote_answer(table, slot, &request, result, bytes, out);
    }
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
    if (!error && thread.tgid != task->process->pid) error = kernel_ptrace_may_access(task, target);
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
                moved = kernel_remote_read(task, target, 0, there, buffer, piece);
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
