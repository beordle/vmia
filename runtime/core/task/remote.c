// Requests to another process of the instance (core/task/remote.h).

#include "core/task/remote.h"

#include "core/errno_map.h"
#include "core/instance/instance.h"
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

// One request's worth of memory, at most a transfer block.
static int64_t remote_memory(KernelTask *task, int32_t pid, unsigned op, uint64_t address, void *buffer,
                             size_t size) {
    KernelRemoteRequest request = {.answerer = KERNEL_REMOTE_MEMORY, .op = op, .target = pid,
                                   .address = address};
    request.length = size;
    if (op == KERNEL_REMOTE_READ) return kernel_remote_call(task, &request, NULL, buffer, size);
    request.size = size;
    return kernel_remote_call(task, &request, buffer, NULL, 0);
}

static int64_t transfer(KernelTask *task, int32_t pid, uint64_t address, unsigned char *buffer, size_t size,
                        unsigned op) {
    const GuestMemory *memory = task->process->memory;
    if (pid == task->process->pid) {
        // Its own memory: as far as it can be read or written, without asking anyone.
        unsigned required = op == KERNEL_REMOTE_READ ? GUEST_READ : GUEST_WRITE;
        size_t done = guest_memory_prefix(memory, (GuestAddress){address}, size, required);
        if (op == KERNEL_REMOTE_WRITE) return (int64_t)guest_copy_out_prefix(memory, (GuestAddress){address}, buffer, done);
        return guest_copy_in(memory, address, buffer, done) ? 0 : (int64_t)done;
    }
    size_t done = 0;
    while (done < size) {
        size_t piece = size - done < KERNEL_TRANSFER_BLOCK ? size - done : KERNEL_TRANSFER_BLOCK;
        int64_t result = remote_memory(task, pid, op, address + done, buffer + done, piece);
        if (result < 0) return done ? (int64_t)done : result;
        done += (size_t)result;
        if ((size_t)result < piece) break;
    }
    return (int64_t)done;
}

int64_t kernel_remote_read(KernelTask *task, int32_t pid, uint64_t address, void *buffer, size_t size) {
    return transfer(task, pid, address, buffer, size, KERNEL_REMOTE_READ);
}

int64_t kernel_remote_write(KernelTask *task, int32_t pid, uint64_t address, const void *buffer, size_t size) {
    return transfer(task, pid, address, (unsigned char *)(uintptr_t)buffer, size, KERNEL_REMOTE_WRITE);
}

// ---- The relay ----------------------------------------------------------------------------------

void kernel_remote_serve(KernelProcess *process, KernelTask *relay) {
    KernelProcessTable *table = kernel_process_table(process);
    if (!table || !kernel_ptable_remote_waiting(table)) return;
    KernelPidRecord self;
    if (kernel_ptable_get(table, process->pid, &self) || !self.host) return;
    unsigned char *bytes = malloc(KERNEL_TRANSFER_BLOCK);
    if (!bytes) return;
    const GuestMemory *memory = process->memory;
    KernelRemoteRequest request;
    uint32_t slot;
    while (kernel_ptable_remote_take(table, KERNEL_REMOTE_MEMORY, self.host, 0, &request, &slot, bytes,
                                     KERNEL_TRANSFER_BLOCK)) {
        int64_t result = -LINUX_EINVAL;
        size_t out = 0;
        if (request.op == KERNEL_REMOTE_READ && request.length <= KERNEL_TRANSFER_BLOCK) {
            size_t size = guest_memory_prefix(memory, (GuestAddress){request.address}, (size_t)request.length, GUEST_READ);
            result = size && guest_copy_in(memory, request.address, bytes, size) ? 0 : (int64_t)size;
            out = (size_t)result;
        } else if (request.op == KERNEL_REMOTE_WRITE && request.length == request.size) {
            // As process_vm_writev: what the guest may write, no further (no FOLL_FORCE).
            size_t size = guest_memory_prefix(memory, (GuestAddress){request.address}, (size_t)request.size, GUEST_WRITE);
            result = (int64_t)guest_copy_out_prefix(memory, (GuestAddress){request.address}, bytes, size);
        }
        kernel_ptable_remote_answer(table, slot, &request, result, bytes, out);
    }
    free(bytes);
    (void)relay;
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
                                                                   : kernel_remote_write(task, target, there, buffer, piece);
            } else {
                moved = kernel_remote_read(task, target, there, buffer, piece);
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
