#ifndef ELF_RUNTIME_CORE_EXEC_RECORD_H
#define ELF_RUNTIME_CORE_EXEC_RECORD_H

// What a process hands a new worker of its instance (refactor/20-speculative-fork.md, step 1).
//
// ---- The exec record --------------------------------------------------------------------------
//
// A vfork child's execve (core/task/vfork.h) runs its program in a clean worker that the host starts
// from an exec record (HostProc.start_exec), not in a copy of the parent's worker: nothing of the
// parent's memory goes along, since execve would throw it all away. The record says the rest:
//   who the process is: its pid, as the process table has it with its parent, groups, session,
//     credentials and limits (the parent commits the credentials execve gives, AT_SECURE with
//     them, at the point of no return: kernel_process_exec)
//   the program: the path execve was given, the ELF file's path and identity, argv and envp. The
//     new worker opens the file again and runs it only when it is the one the parent prepared
//     (its device, inode, size and times), so the credentials it got stay its own; it reads the
//     interpreter by path, as execve does
//   its file state: working directory, umask, and the descriptors that survive execve
//   its signals: the dispositions and the mask (execve's own changes the new worker makes:
//     kernel_signal_on_exec). What is pending when it starts waits in the table
//     (kernel_ptable_queue_signal) for the new worker, the pid's host now, which takes it as it
//     starts.
// Its robust list and clear_child_tid end with the old program (kernel_process_exec), as on Linux.
//
// ---- Descriptors ------------------------------------------------------------------------------
//
// A descriptor that can live in another worker travels as its open file: a host file (the host's
// part, KernelHandoffFiles: its handle goes beside the stream, which a Linux host sends in
// SCM_RIGHTS and a Windows host's new process inherits), a tmpfs regular file (by its mount and
// shared description ID), or an AF_UNIX socket (by endpoint). The parent reserves the child's
// holds before it starts (kernel_files_fork_prepare). Other tmpfs files travel by mount, inode
// and position. Descriptors that share an open file description share the new worker's wrapper.
// The Windows fork snapshot carries its descriptors the same way. A file of a mount travels by the
// mount's key (kernel_files_mount_key), so the stream starts with the process's mount namespace:
// the new worker joins it and attaches its run-time mounts (kernel_mount_space_join) before it
// adopts a descriptor or a working directory.
//
// The stream is core/snapshot/snapshot.h's format with sections of its own. It never outlives the start of
// the worker that reads it, which is the same build: it has no versions.

#include "core/fd/files.h"
#include "core/task/program.h"
#include "core/snapshot/snapshot.h"
#include "core/task/task.h"

#include <stddef.h>
#include <stdint.h>

struct Instance;
struct GuestSockets;

// The host's part: its own open files.
typedef struct KernelHandoffFiles {
    // Writes host file `resource` of `files` for another worker: the handle the other process
    // opens it from in *handle, which travels beside the stream, and whatever else it needs into
    // `out`. Only inherited descriptors reserve a child hold (`share_description`). Returns 1,
    // 0 when `resource` is no host file and nothing was written, or a negative errno.
    int (*put)(const KernelFiles *files, const GuestFdResource *resource, int share_description,
               int64_t *handle, SnapshotWriter *out);
    // In the new worker: the open file again, from the handle as it arrived (it takes it) and what
    // put wrote. 0 or a negative errno.
    int (*get)(KernelFiles *files, struct Instance *instance, int64_t handle, SnapshotReader *in,
               GuestFdResource *out);
    // Optional: lets go of a handle put made, once the stream is done with.
    void (*drop)(int64_t handle);
    // Optional native socket transport. The sender passes socket numbers separately from handles.
    // The receiver supplies the host's packets and its guest socket services before adopting.
    int (*open_socket)(const void *packets, size_t size, uint32_t index, uintptr_t *socket);
    const struct GuestSockets *guest_sockets;
    const void *socket_packets;
    size_t socket_packets_size;
    // The most handles one stream may carry (0: no limit); a host file past it cannot travel.
    size_t handle_limit;
} KernelHandoffFiles;

// A stream being written, with the handles beside it.
typedef struct KernelHandoff {
    SnapshotWriter writer;
    unsigned char *data;
    size_t size, capacity;
    int64_t *handles;
    size_t handle_count, handle_capacity;
    uintptr_t *sockets;
    size_t socket_count, socket_capacity;
    const KernelHandoffFiles *host;
} KernelHandoff;

// Starts a stream; `handoff` stays where it is until kernel_handoff_release.
void kernel_handoff_init(KernelHandoff *handoff, const KernelHandoffFiles *host);
// The descriptors of `files`. KERNEL_HANDOFF_EXEC: only those that survive execve. With
// KERNEL_HANDOFF_EVERY, each must travel: -LINUX_ENOTSUP for one that cannot; otherwise it is left
// out. 0 or a negative errno.
enum { KERNEL_HANDOFF_EXEC = 1, KERNEL_HANDOFF_EVERY = 2 };
int kernel_handoff_put_files(KernelHandoff *handoff, const KernelFiles *files, unsigned how);
// Ends the stream: handoff->data and ->size hold it. 0 or a negative errno.
int kernel_handoff_finish(KernelHandoff *handoff);
// Drops the handles (KernelHandoffFiles.drop) and the stream.
void kernel_handoff_release(KernelHandoff *handoff);

// In the new worker, once it is the instance's guest process and has its mounts: the stream's
// descriptors, installed in files->table at their numbers, from `handles` as they arrived (in the
// order the stream put them). 0 or a negative errno.
int kernel_handoff_get_files(const void *data, size_t size, KernelFiles *files, KernelProcess *process,
                             const KernelHandoffFiles *host, const int64_t *handles, size_t count);

// The vfork child `task` runs calls execve, with `program` prepared: the program runs in a clean
// worker that HostProc.start_exec starts from the exec record. Returns a negative errno with
// nothing done (-LINUX_ENOTSUP: the host has no clean workers, or with KERNEL_HANDOFF_EVERY in
// `how`, a descriptor cannot travel), for the host to carry out the execve its own way. Otherwise
// the child is gone from the thread, past the point of no return: the host joins the parent
// (kernel_vfork_join) with what this returns, the new worker's host identity; or 0 when the host
// could not start one, and the child ended as killed by SIGSEGV (kernel_vfork_exit), as Linux ends a
// process whose execve fails past that point. With the locks of KSYS_LOCK_ALL held.
//
// Where the call may park (core/event/park.h), the host may answer that the start goes on
// (HostProc.start_exec, -LINUX_EINPROGRESS): past the point of no return already, this returns
// KERNEL_PARK then, with the start kept by the park, and the call is run again once it is over.
// A wait only its end finishes, as Linux's own past that point: a signal does not end it.
int64_t kernel_exec_record_start(KernelTask *task, const KernelProgram *program, const KernelHandoffFiles *host,
                                 unsigned how);
// The run again of an execve whose start went on: what the host calls before anything else of
// the call, the program not prepared again. 0 when there is none; otherwise 1 with in *started
// what kernel_exec_record_start returns, which may be KERNEL_PARK again while the start goes on.
int kernel_exec_record_pending(KernelTask *task, int64_t *started);

// A start of a clean worker that went on after HostProc.start_exec answered. Opaque to the host.
typedef struct KernelExecStart KernelExecStart;
// The host: the start is over, with `result` as start_exec would have returned it (the new
// worker's host identity, or a negative errno). The thread that waits for it looks again. Called
// in the process, on the thread that runs its kernel, before that thread ends; a host that runs
// guest threads M:1 calls it from its scheduler.
void kernel_exec_started(KernelExecStart *start, int64_t result);

// In the new worker, which is guest process task->process->pid (kernel_process_forked) with its
// mounts: the record's process state, descriptors and program. `exec` gets the program, its file
// open and read (exec->contents), for kernel_program_prepare. 0 or a negative errno; the worker
// cannot run the process then, and ends it.
int kernel_exec_record_adopt(const void *data, size_t size, KernelTask *task, KernelFiles *files,
                             const KernelHandoffFiles *host, const int64_t *handles, size_t count, KernelExec *exec);

#endif
