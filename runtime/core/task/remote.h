#ifndef VMIA_CORE_REMOTE_H
#define VMIA_CORE_REMOTE_H

// Requests to another process of the instance (refactor/32-ptrace.md, 3.3): its memory read or
// written, whether it runs or not (process_vm_readv, process_vm_writev, PTRACE_PEEK* and POKE*,
// /proc/PID/mem), and what a thread stopped for its tracer answers itself (its registers:
// core/task/ptrace.c). Another process
// is another host process, whose memory only it can reach: the relay thread of that host process
// (kernel_signal_relay) answers memory requests, under its address space's read lock, as Linux's
// access_process_vm reads a running process's memory beside its threads. The request is a record of
// the process table (KernelRemoteRequest), its bytes the requester's transfer block, at most
// KERNEL_TRANSFER_BLOCK of them at a time.

#include "core/instance/process_table.h"

#include <stddef.h>
#include <stdint.h>

struct KernelTask;
struct KernelProcess;

// What a request asks (KernelRemoteRequest.op). The relay answers the memory ones, and makes a
// thread of its process look at a trap; the others are the stopped thread's (core/task/ptrace.c).
enum {
    KERNEL_REMOTE_READ = 1,   // `length` bytes at `address`: as many as can be read from there
    KERNEL_REMOTE_WRITE,      // the input to `address`: as many as the guest may write there
    KERNEL_REMOTE_FORCE_READ,  // as a debugger reads (FOLL_FORCE): what the guest may not read too
    KERNEL_REMOTE_FORCE_WRITE, // as a debugger writes (FOLL_FORCE): its code too
    KERNEL_REMOTE_TRAP,        // thread `address` of the process looks at the trap its tracer set
                               // (kernel_signal_trap): PTRACE_INTERRUPT
    KERNEL_REMOTE_RESIDENT,    // refresh the guest RSS of process identity 'address'
    KERNEL_REMOTE_USAGE,       // private RSS and one slice of shared residency for the instance
    KERNEL_REMOTE_THREAD_OPS = 16,
};

// Makes `request` (its answerer, op, target and address) of thread `task`, with `size` input bytes
// at `input` (at most KERNEL_TRANSFER_BLOCK), and waits for its answer: the result, with up to
// `capacity` bytes of what came back copied to `output` and request->size what came back. -ESRCH
// (kernel_ptable_remote_call), -EINTR for a signal before anyone took it, -ENOMEM when the host
// cannot commit the transfer block, -ENOSYS without an instance.
int64_t kernel_remote_call(struct KernelTask *task, KernelRemoteRequest *request, const void *input,
                           void *output, size_t capacity);

// `size` bytes of process `pid`'s memory (its canonical pid) at `address`, to or from `buffer` in
// this process: the bytes done, which stop at the first that cannot be, or a negative Linux errno
// (-ESRCH: no such process, or `space`, when not 0, is no longer its address space:
// kernel_ptable_space). A process's own memory is copied directly. With `force`, as a debugger
// (Linux's FOLL_FORCE): what the guest may not read (PROT_NONE) or write (its code) too.
int64_t kernel_remote_read(struct KernelTask *task, int32_t pid, uint32_t space, uint64_t address, void *buffer,
                           size_t size, int force);
int64_t kernel_remote_write(struct KernelTask *task, int32_t pid, uint32_t space, uint64_t address,
                            const void *buffer, size_t size, int force);

// The relay of `process`'s host process (`relay`, its stand-in task, holding the SIGNAL class's
// locks, or the host's lock): answers the memory requests made of it.
void kernel_remote_serve(struct KernelProcess *process, struct KernelTask *relay);

// Refresh a procfs view on demand, without sending guest addresses to the reader.
int kernel_remote_resident(struct KernelTask *task, KernelPidRecord *process);

// process_vm_readv and process_vm_writev (`write`).
int64_t kernel_sys_process_vm(struct KernelTask *task, const uint64_t args[6], int write);

#endif
