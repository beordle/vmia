#include "snapshot.h"
#include "snapshot_lazy.h"
#include "host/win32/postcopy_tcp.h"
#include "core/snapshot/http_source.h"
#include "core/snapshot/lazy.h"
#include "control.h"
#include "broker.h"
#include "core/instance/camera.h"
#include "fd_events.h"
#include "host_file.h"
#include "memory.h"
#include "win_hal.h"
#include "host/win32/errno_map.h"
#include "../../core/fs/kernfs.h"
#include "core/fs/tmpfs.h"
#include "core/fs/imagefs.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <limits.h>
#include <stdio.h>
#include "core/task/clock.h"
#include <stdlib.h>
#include <string.h>

// The process the control channel serves.
static const WindowsSnapshotProcess *served;
static const WindowsSnapshotProcess *participant;
WindowsCheckpoint *windows_checkpoint;

WindowsSharedInstance *windows_snapshot_map_instance(HANDLE section) {
    return MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, sizeof(WindowsSharedInstance));
}

static LONG phase(void) { return InterlockedCompareExchange(&windows_checkpoint->phase, 0, 0); }

// The generation prevents a late worker from claiming the same slot in a later capture.
enum { MEMBER_STATE_MASK = 7, MEMBER_GENERATION_STEP = MEMBER_STATE_MASK + 1 };

static LONG member_ticket(WindowsCheckpointMember *member) {
    return InterlockedCompareExchange(&member->state, 0, 0);
}

static LONG member_state(WindowsCheckpointMember *member) {
    return member_ticket(member) & MEMBER_STATE_MASK;
}

static void change_member_state(WindowsCheckpointMember *member, LONG state) {
    InterlockedExchange(&member->state, (member_ticket(member) & ~MEMBER_STATE_MASK) | state);
}

static int wait_member(WindowsCheckpointMember *member, LONG expected) {
    ULONGLONG start = GetTickCount64();
    while (member_state(member) != expected) {
        if (GetTickCount64() - start > 15000) return -LINUX_ETIMEDOUT;
        Sleep(1);
    }
    return 0;
}

// The control thread's task: not one of the process's threads, but it holds the process's locks
// as one would while it stops them and writes the snapshot.
static KernelTask control_task;

// KernelSnapshotSave.untouched, of the process's memory (`host`).
static int untouched_pages(void *host, uint64_t start, uint64_t size, unsigned char *map) {
    return windows_memory_untouched(host, start, size, map);
}

static KernelSnapshotSave capture_state(const WindowsSnapshotProcess *process, const MmSpace *memory, int same_cpu) {
    return (KernelSnapshotSave){
        .same_cpu_only = same_cpu,
        .process = process->process, .files = process->files, .memory = memory,
        .brk_start = process->image->brk_start, .brk = process->image->brk, .cpu = process->cpu,
        .isa = process->isa, .proc = process->proc, .untouched = untouched_pages, .host = &process->image->memory,
        .thread_state = process->thread_state, .extra_save = process->extra_save, .compress_blocks = 1};
}

static uint64_t description_key(const GuestFdResource *file) {
    KernelObjectId id;
    if (kernel_tmpfs_share_file(file, NULL, 0, &id) > 0) return (uint64_t)id.generation << 32 | id.index;
    return windows_file_snapshot_key(file);
}

static void capture_member(unsigned slot, KernelTask *task) {
    WindowsCheckpointMember *member = &windows_checkpoint->member[slot];
    MmSpace space = windows_memory_space(&participant->image->memory, &participant->image->allocations);
    KernelSnapshotSave save = capture_state(participant, &space, windows_checkpoint->same_cpu);
    if (windows_checkpoint->count > 1) {
        save.session_member = slot ? SNAPSHOT_SESSION_PEER : SNAPSHOT_SESSION_LEADER;
        save.description_key = description_key;
        if (slot) save.extra_save = NULL;
    }
    SnapshotBuffer bytes = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, snapshot_collect, &bytes);
    int error = kernel_snapshot_capture(task, &save, &writer);
    snapshot_writer_release(&writer);
    if (!error) {
        HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                            (DWORD)((uint64_t)bytes.size >> 32), (DWORD)bytes.size, NULL);
        void *view = section ? MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, bytes.size) : NULL;
        if (!view) error = -LINUX_ENOMEM;
        else {
            memcpy(view, bytes.data, bytes.size);
            UnmapViewOfFile(view);
            error = windows_broker_hold(task->process->instance, (intptr_t)section, &member->lease);
        }
        if (section) CloseHandle(section);
    }
    // Why goes to the client that asked, not to the guest's standard error.
    snprintf(member->message, sizeof(member->message), "%s",
             !error ? "" : save.message[0] ? save.message : "cannot retain the captured image");
    member->error = error;
    member->size = bytes.size;
    free(bytes.data);
    change_member_state(member, WIN_MEMBER_CAPTURED);
}

static DWORD WINAPI checkpoint_member(void *argument) {
    (void)argument;
    KernelTask task = {.process = participant->process};
    kernel_current = &task;
    // Restorers start serially. Let them all reach READY before scanning
    // the pack. A concurrent local cut can always send literal pages.
    KernelImageFs *image = task.process->instance->root_image;
    if (image && image->pinned && image->has_snapshot_identity) {
        while (phase() == WIN_CHECKPOINT_RESTORE) Sleep(1);
        kernel_imagefs_index_pages(image);
    }
    for (;;) {
        if (phase() != WIN_CHECKPOINT_FREEZE) { Sleep(10); continue; }
        unsigned slot = 0;
        while (slot < windows_checkpoint->count &&
               windows_checkpoint->member[slot].pid != (uint32_t)task.process->pid) ++slot;
        if (slot == windows_checkpoint->count) { Sleep(10); continue; }
        WindowsCheckpointMember *member = &windows_checkpoint->member[slot];
        LONG ticket = member_ticket(member);
        if ((ticket & MEMBER_STATE_MASK) != WIN_MEMBER_WAIT || member->pid != (uint32_t)task.process->pid ||
            phase() != WIN_CHECKPOINT_FREEZE ||
            InterlockedCompareExchange(&member->state, ticket | WIN_MEMBER_FREEZING, ticket) != ticket) {
            Sleep(10);
            continue;
        }
        if (phase() != WIN_CHECKPOINT_FREEZE) {
            change_member_state(member, WIN_MEMBER_DONE);
            continue;
        }
        kernel_snapshot_freeze(&task);
        change_member_state(member, WIN_MEMBER_FROZEN);
        for (;;) {
            LONG current = phase();
            if (current == WIN_CHECKPOINT_ABORT || current == WIN_CHECKPOINT_IDLE || current == WIN_CHECKPOINT_EXIT)
                break;
            if (current == WIN_CHECKPOINT_CAPTURE &&
                InterlockedCompareExchange(&windows_checkpoint->capture_index, 0, 0) == (LONG)slot &&
                member_state(member) == WIN_MEMBER_FROZEN)
                capture_member(slot, &task);
            else Sleep(1);
        }
        int end = phase() == WIN_CHECKPOINT_EXIT;
        if (!end) kernel_snapshot_resume(&task);
        change_member_state(member, WIN_MEMBER_DONE);
        if (end) {
            if (slot) ExitProcess(0);
            return 0;
        }
    }
}

int windows_snapshot_join(HANDLE section, const WindowsSnapshotProcess *process, int enable) {
    if (participant) return 0;
    if (!windows_checkpoint) {
        WindowsSharedInstance *shared = windows_snapshot_map_instance(section);
        if (!shared) return -1;
        windows_checkpoint = &shared->checkpoint;
    }
    if (enable) InterlockedExchange(&windows_checkpoint->enabled, 1);
    if (!InterlockedCompareExchange(&windows_checkpoint->enabled, 0, 0)) return 0;
    participant = process;
    HANDLE thread = CreateThread(NULL, 0, checkpoint_member, NULL, 0, NULL);
    if (!thread) return -1;
    CloseHandle(thread);
    return 0;
}

int windows_snapshot_wait_release(void) {
    if (!windows_checkpoint) return 0;
    while (phase() == WIN_CHECKPOINT_RESTORE) Sleep(1);
    return phase() == WIN_CHECKPOINT_ABORT ? -1 : 0;
}

int windows_snapshot_ready(unsigned index) {
    if (!windows_checkpoint) return 0;
    if (phase() == WIN_CHECKPOINT_ABORT) return -1;
    if (phase() != WIN_CHECKPOINT_RESTORE) return 0;
    if (index >= windows_checkpoint->count) return -1;
    InterlockedExchange(&windows_checkpoint->member[index].state, WIN_MEMBER_FROZEN);
    return windows_snapshot_wait_release();
}

static int members(int checking) {
    KernelProcessTable *table = kernel_process_table(served->process);
    KernelPidTable *records = table->records;
    uint32_t owner = (uint32_t)served->process->pid;
    unsigned count = 0;
    int error = 0;
    kernel_ptable_lock_word(table, &records->lock);
    for (unsigned i = 0; !error && i < records->used; ++i) {
        KernelPidRecord *record = &records->records[i];
        if (record->kind != KERNEL_PID_PROCESS || record->state == KERNEL_PID_FREE ||
            record->state == KERNEL_PID_ZOMBIE) continue;
        if (++count > SNAPSHOT_SESSION_LIMIT || record->host <= 0 || record->host > UINT32_MAX) {
            error = -LINUX_ENOTSUP;
        } else if (checking) {
            unsigned j = 0;
            while (j < windows_checkpoint->count && windows_checkpoint->member[j].pid != (uint32_t)record->id) ++j;
            if (j == windows_checkpoint->count || windows_checkpoint->member[j].host != (uint32_t)record->host)
                error = -LINUX_EBUSY;
        } else {
            unsigned j = record->id == (int32_t)owner ? 0 : 1;
            while (j < SNAPSHOT_SESSION_LIMIT && windows_checkpoint->member[j].pid) ++j;
            if (j == SNAPSHOT_SESSION_LIMIT) error = -LINUX_ENOSPC;
            else windows_checkpoint->member[j] = (WindowsCheckpointMember){
                .pid = (uint32_t)record->id, .host = (uint32_t)record->host};
        }
    }
    kernel_ptable_unlock_word(&records->lock);
    if (!error && checking && count != windows_checkpoint->count) error = -LINUX_EBUSY;
    if (!error && !checking) windows_checkpoint->count = count;
    return error;
}

// Waits until no process of the instance is ending (kernel_ptable_ending): one that has begun to
// exit (exit_process's kernel_ptable_begin_exit) is no longer a worker that freezes, nor yet the
// zombie the snapshot keeps in the process table; listed as a member it would never freeze, and the
// capture time out. It becomes a zombie once the broker sees its host process end
// (kernel_instance_process_gone). As wait_member, by looking again, 15 seconds at most
// (refactor/11-snapshot.md, "成员是冻结之后的进程").
static int settle_members(void) {
    KernelProcessTable *table = kernel_process_table(served->process);
    ULONGLONG start = GetTickCount64();
    for (;;) {
        int ending = 0;
        int32_t ids[64];
        int32_t after = 0;
        for (;;) {
            int count = kernel_ptable_list(table, after, 0, ids, 64);
            for (int i = 0; i < count && !ending; ++i)
                ending = ids[i] != served->process->pid && kernel_ptable_ending(table, ids[i]) == KERNEL_PID_ENDING;
            if (ending || count < 64) break;
            after = ids[count - 1];
        }
        if (!ending) return 0;
        if (GetTickCount64() - start > 15000) return -LINUX_ETIMEDOUT;
        Sleep(1);
    }
}

// All threads in the only guest process can park on the existing control
// task. Recheck membership under the freeze before using the single-process
// format. The control stream already frames large writes.
static int take_local(int same_cpu, int (*emit)(void *, const void *, size_t), void *context,
                      char *message, size_t capacity) {
    kernel_current = &control_task;
    InterlockedExchange(&windows_checkpoint->phase, WIN_CHECKPOINT_LOCAL);
#ifdef VMIA_HANDOFF_PROFILE
    long long start = host_clock_monotonic_ns();
#endif
    kernel_snapshot_freeze(&control_task);
#ifdef VMIA_HANDOFF_PROFILE
    long long frozen = host_clock_monotonic_ns();
#endif
    int error = members(1);
    if (error == -LINUX_EBUSY) {
        // A process came (or went) between the list and the freeze: let this one go on and list
        // again, so that the processes saved are those there once the instance is frozen.
        kernel_snapshot_resume(&control_task);
        InterlockedExchange(&windows_checkpoint->phase, WIN_CHECKPOINT_IDLE);
        kernel_current = NULL;
        return -LINUX_EAGAIN;
    }
    if (error) return kernel_snapshot_fail(message, capacity, error, "session changed during local freeze");
    WindowsImage *image = served->image;
    MmSpace space = windows_memory_space(&image->memory, &image->allocations);
    KernelSnapshotSave save = capture_state(served, &space, same_cpu);
    SnapshotWriter writer;
    snapshot_writer_init(&writer, emit, context);
    error = kernel_snapshot_capture(&control_task, &save, &writer);
    snapshot_writer_release(&writer);
    if (error) snprintf(message, capacity, "%s", save.message);
#ifdef VMIA_HANDOFF_PROFILE
    fprintf(stderr, "handoff capture-stream %lld %lld %lld\n", start, frozen, (long long)host_clock_monotonic_ns());
#endif
    return error;
}

static int take_members(int same_cpu, int (*emit)(void *, const void *, size_t), void *context, char *message,
                        size_t capacity) {
    if (phase() == WIN_CHECKPOINT_RUN) InterlockedExchange(&windows_checkpoint->phase, WIN_CHECKPOINT_IDLE);
    if (phase() == WIN_CHECKPOINT_ABORT) {
        unsigned i = 0;
        while (i < windows_checkpoint->count && member_state(&windows_checkpoint->member[i]) == WIN_MEMBER_DONE) ++i;
        if (i == windows_checkpoint->count) InterlockedExchange(&windows_checkpoint->phase, WIN_CHECKPOINT_IDLE);
    }
    if (phase() != WIN_CHECKPOINT_IDLE)
        return kernel_snapshot_fail(message, capacity, -LINUX_EBUSY, "the previous capture has not thawed");
    memset(windows_checkpoint->member, 0, sizeof(windows_checkpoint->member));
    windows_checkpoint->same_cpu = same_cpu;
    int error = settle_members();
    if (error) return kernel_snapshot_fail(message, capacity, error, "a process of the instance did not finish exiting");
    error = members(0);
    if (error) return kernel_snapshot_fail(message, capacity, error, "cannot enumerate the session's live workers");
    unsigned count = windows_checkpoint->count;
    if (count == 1) {
        if (windows_checkpoint->member[0].pid != (uint32_t)served->process->pid)
            return kernel_snapshot_fail(message, capacity, -LINUX_EBUSY, "session owner changed");
        return take_local(same_cpu, emit, context, message, capacity);
    }
    LONG generation = windows_checkpoint->capture_generation;
    generation = generation > LONG_MAX - MEMBER_GENERATION_STEP ? MEMBER_GENERATION_STEP
                                                                : generation + MEMBER_GENERATION_STEP;
    windows_checkpoint->capture_generation = generation;
    for (unsigned i = 0; i < count; ++i) InterlockedExchange(&windows_checkpoint->member[i].state, generation);
    InterlockedExchange(&windows_checkpoint->phase, WIN_CHECKPOINT_FREEZE);
    for (unsigned i = 0; !error && i < count; ++i)
        error = wait_member(&windows_checkpoint->member[i], WIN_MEMBER_FROZEN);
    if (!error) error = members(1);
    if (error) return kernel_snapshot_fail(message, capacity, error, "a session worker did not freeze or membership changed");
    InterlockedExchange(&windows_checkpoint->capture_index, -1);
    InterlockedExchange(&windows_checkpoint->phase, WIN_CHECKPOINT_CAPTURE);
    SnapshotMember image[SNAPSHOT_SESSION_LIMIT] = {0};
    const char *return_message = NULL; // a member's own account of why it could not be captured
    for (unsigned i = 0; !error && i < count; ++i) {
        WindowsCheckpointMember *member = &windows_checkpoint->member[i];
        InterlockedExchange(&windows_checkpoint->capture_index, (LONG)i);
        error = wait_member(member, WIN_MEMBER_CAPTURED);
        if (!error && (error = member->error)) {
            member->message[sizeof(member->message) - 1] = 0;
            return_message = member->message;
        }
        int64_t handle;
        if (!error) error = windows_broker_fetch(served->process->instance, member->lease, 1, &handle);
        if (!error) {
            member->lease = 0;
            const void *data = MapViewOfFile((HANDLE)(uintptr_t)handle, FILE_MAP_READ, 0, 0, (size_t)member->size);
            CloseHandle((HANDLE)(uintptr_t)handle);
            if (!data) error = -LINUX_EIO;
            else image[i] = (SnapshotMember){.pid = member->pid, .image = {.data = data, .size = (size_t)member->size}};
        }
        if (error && return_message) kernel_snapshot_fail(message, capacity, error, "%s", return_message);
        else if (error) kernel_snapshot_fail(message, capacity, error, "cannot capture session guest %u", member->pid);
    }
    if (!error) {
        SnapshotWriter writer;
        snapshot_writer_init(&writer, emit, context);
        error = snapshot_session_write(&writer, image, count);
        snapshot_writer_release(&writer);
        if (error) kernel_snapshot_fail(message, capacity, error, "cannot write the session object directory");
    }
    for (unsigned i = 0; i < count; ++i)
        if (image[i].image.data) UnmapViewOfFile(image[i].image.data);
    return error;
}

// The members are listed before the freeze, which a lone process takes itself (take_local) and
// checks again: when the instance changed in between, it is listed again, a few times at most.
static int take_session(int same_cpu, int (*emit)(void *, const void *, size_t), void *context, char *message,
                        size_t capacity) {
    for (int attempt = 0; attempt < 8; ++attempt) {
        int error = take_members(same_cpu, emit, context, message, capacity);
        if (error != -LINUX_EAGAIN) return error;
    }
    return kernel_snapshot_fail(message, capacity, -LINUX_EBUSY, "the instance's processes kept changing during the freeze");
}

// The process ends because a command said so: the client reads its answer first.
static _Noreturn void end_process(UINT status) {
    windows_control_flush();
    windows_record_exit_usage(served->process);
#ifdef VMIA_HANDOFF_PROFILE
    fprintf(stderr, "handoff exiting %lld\n", (long long)host_clock_monotonic_ns());
#endif
    ExitProcess(status);
}

// ControlHost.take
static int take_snapshot(void *host, int same_cpu, int (*emit)(void *context, const void *data, size_t size),
                         void *context, char *message, size_t capacity) {
    (void)host;
    const char *busy = served && served->busy ? served->busy() : NULL;
    if (busy) {
        snprintf(message, capacity, "%s", busy);
        return -LINUX_EBUSY;
    }
    if (participant) return take_session(same_cpu, emit, context, message, capacity);
    kernel_current = &control_task; // what the waits it makes let go of
    WindowsImage *image = served->image;
    MmSpace space = windows_memory_space(&image->memory, &image->allocations);
    KernelSnapshotSave save = capture_state(served, &space, same_cpu);
    SnapshotWriter writer;
    snapshot_writer_init(&writer, emit, context);
    int error = kernel_snapshot_take(&control_task, &save, &writer);
    snapshot_writer_release(&writer);
    if (error) snprintf(message, capacity, "%s", save.message);
    return error;
}

// ControlHost.resume
static void resume_after_snapshot(void *host, int end) {
    (void)host;
    if (participant && phase() == WIN_CHECKPOINT_LOCAL) {
        if (end) end_process(0);
        kernel_snapshot_resume(&control_task);
        InterlockedExchange(&windows_checkpoint->phase, WIN_CHECKPOINT_IDLE);
        kernel_current = NULL;
        return;
    }
    if (participant) {
        if (phase() != WIN_CHECKPOINT_FREEZE && phase() != WIN_CHECKPOINT_CAPTURE) return;
        InterlockedExchange(&windows_checkpoint->phase, end ? WIN_CHECKPOINT_EXIT : WIN_CHECKPOINT_ABORT);
        for (unsigned i = 0; i < windows_checkpoint->count; ++i) {
            WindowsCheckpointMember *member = &windows_checkpoint->member[i];
            LONG ticket = member_ticket(member);
            if ((ticket & MEMBER_STATE_MASK) == WIN_MEMBER_WAIT)
                InterlockedCompareExchange(&member->state, ticket | WIN_MEMBER_DONE, ticket);
            if (!wait_member(member, WIN_MEMBER_DONE) && member->lease) {
                (void)windows_broker_release(served->process->instance, member->lease);
                member->lease = 0;
            }
        }
        if (end) end_process(0);
        return;
    }
    if (end) end_process(0);
    kernel_snapshot_resume(&control_task);
}

// `stop` is not this process's to answer: the launcher ends the instance (host/win32/control.h).
//
// ControlHost.other: the instance's devices.
static int device_command(void *host, const char *command, char *message, size_t capacity) {
    (void)host;
    static const char select[] = "audio-select ";
    const char *device;
    int error;
    if (!strncmp(command, select, sizeof(select) - 1)) {
        const char *direction = command + sizeof(select) - 1;
        int input = !strncmp(direction, "input ", 6);
        if (!input && strncmp(direction, "output ", 7)) return -LINUX_EINVAL;
        device = input ? "the input device" : "the output device";
        error = windows_broker_audio_select(input, direction + (input ? 6 : 7));
    } else {
        int camera = !strncmp(command, "camera-", 7);
        if (!camera && strncmp(command, "audio-", 6)) return -LINUX_EINVAL;
        const char *action = command + (camera ? 7 : 6);
        int attach = !strcmp(action, "attach");
        if (!attach && strcmp(action, "detach")) return -LINUX_EINVAL;
        device = camera ? "the virtual camera" : "host audio";
        if (camera) {
            kernel_current = &control_task;
            error = kernel_camera_set(served->process->instance, attach);
        } else {
            error = windows_broker_audio_set_attached(attach);
        }
    }
    if (error) snprintf(message, capacity, "cannot change %s (errno %d)", device, -error);
    return error;
}

// What starts vmia exec's processes (windows_snapshot_control), or NULL.
static WindowsControlSpawn spawn_outside;

// ControlHost.exec: one more process in the instance, which this worker starts and answers for.
static int exec_command(void *host, const ControlStream *stream, char *message, size_t capacity) {
    (void)host;
    return windows_control_exec(stream, kernel_process_table(served->process), spawn_outside, message, capacity);
}

static const ControlHost control_host = {
    .take = take_snapshot, .resume = resume_after_snapshot, .other = device_command, .exec = exec_command,
};
static const ControlHost control_host_without_exec = {
    .take = take_snapshot, .resume = resume_after_snapshot, .other = device_command,
};

int windows_snapshot_control(HANDLE take, const WindowsSnapshotProcess *process, WindowsControlSpawn spawn) {
    if (take == INVALID_HANDLE_VALUE) return 0;
    served = process;
    spawn_outside = spawn;
    control_task = (KernelTask){.process = process->process};
    return windows_control_start(take, spawn ? &control_host : &control_host_without_exec);
}

// The program, as a fork child takes it: its path, its open file and its arguments, which the
// restore gave /proc/self. NULL, or what failed.
static int win32_extra_section_cb(KernelSnapshotRestore *restore, uint32_t type, uint32_t flags,
                                  SnapshotReader *in) {
    (void)flags;
    if (type != SNAPSHOT_DEVICE || !in->size || !restore->extra_section_ctx) return 0;
    return kernel_snapshot_device_inbox_push((KernelSnapshotDeviceInbox *)restore->extra_section_ctx, in);
}

static const char *adopt_program(const KernelProcFs *proc, KernelExec *exec) {
    snprintf(exec->path, sizeof(exec->path), "%s", proc->exe_path);
    snprintf(exec->program, sizeof(exec->program), "%s", proc->exe_path);
    if (proc->exe_file) exec->file = guest_file_retain(proc->exe_file);
    size_t argc = 0, length;
    for (size_t at = 0; at < proc->cmdline_len; at += length + 1, ++argc)
        length = strnlen(proc->cmdline + at, proc->cmdline_len - at);
    if (!(exec->argv = calloc(argc + 1, sizeof(*exec->argv)))) return "cannot allocate the arguments";
    for (size_t at = 0; exec->argc < argc; at += length + 1) {
        length = strnlen(proc->cmdline + at, proc->cmdline_len - at);
        char *argument = malloc(length + 1);
        if (!argument) return "cannot allocate the arguments";
        memcpy(argument, proc->cmdline + at, length);
        argument[length] = 0;
        exec->argv[exec->argc++] = argument;
    }
    return NULL;
}

int windows_snapshot_open_file(HANDLE file, const void **data, size_t *length) {
    LARGE_INTEGER size;
    HANDLE section = GetFileSizeEx(file, &size) && size.QuadPart > 0 && (uint64_t)size.QuadPart <= SIZE_MAX
                         ? CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
    *data = section ? MapViewOfFile(section, FILE_MAP_READ, 0, 0, (size_t)size.QuadPart) : NULL;
    if (section) CloseHandle(section);
    if (!*data) return -LINUX_EIO;
    *length = (size_t)size.QuadPart;
    return 0;
}

static int share_description(KernelSnapshotRestore *restore, unsigned id, GuestFileDescription **file) {
    WindowsFileRecord *saved = &windows_checkpoint->descriptions[id - 1];
    Instance *instance = restore->process->instance;
    if (*file) {
        const GuestFdResource *resource = guest_file_resource(*file);
        WindowsFileRecord record;
        int result = windows_file_snapshot_export(instance, resource, &record);
        if (result <= 0) return result;
        int64_t lease;
        int error = instance->hold_handle(instance, (intptr_t)record.handle, &lease);
        CloseHandle((HANDLE)(uintptr_t)record.handle);
        if (error) return error;
        record.handle = (uint64_t)lease;
        *saved = record;
        return 0;
    }
    GuestFdResource resource;
    int error;
    if (saved->handle) {
        int64_t handle;
        error = instance->fetch_handle(instance, (int64_t)saved->handle, 0, &handle);
        if (error) return error;
        WindowsFileRecord record = *saved;
        record.handle = (uint64_t)handle;
        error = windows_file_snapshot_import(instance, &record, restore->block, &resource);
    } else {
        return 0;
    }
    if (error) return error;
    *file = guest_file_create(restore->files->table, resource);
    return *file ? 1 : -LINUX_ENOMEM;
}

int windows_snapshot_machine(HANDLE file, const char *restore_url, unsigned index, GuestMachine *machine) {
    if (restore_url && !strncmp(restore_url, "tcp://", 6)) {
        SnapshotPostCopySource *pc = calloc(1, sizeof(*pc));
        SnapshotSource src;
        int error = -LINUX_EIO;
        if (pc && win32_postcopy_connect_tcp(restore_url, &src, pc, NULL, 0) == 0) {
            SnapshotSessionSource *sess = calloc(1, sizeof(*sess));
            int grouped = sess ? snapshot_session_read_source(&src, sess) : -LINUX_ENOMEM;
            uint64_t offset = 0, msize = src.size;
            if (grouped == 1 && index < sess->session.members) {
                offset = sess->member_span[index].offset;
                msize = sess->member_span[index].size;
            }
            if (grouped >= 0 && (!grouped || index < sess->session.members)) {
                size_t probe = msize < 512 ? (size_t)msize : 512;
                unsigned char buf[512];
                if (probe >= 32 && src.read(src.context, offset, probe, buf) == 0)
                    error = kernel_snapshot_machine(buf, probe, machine);
            }
            snapshot_session_source_release(sess);
            free(sess);
            snapshot_postcopy_client_destroy(pc);
        }
        free(pc);
        return error;
    }
    if (restore_url) {
        SnapshotHttpSource *hsrc = calloc(1, sizeof(*hsrc));
        SnapshotSource src;
        int allow_http = strncmp(restore_url, "http://", 7) == 0;
        int error = -LINUX_EIO;
        if (hsrc && snapshot_source_http_init(&src, hsrc, NULL, restore_url, allow_http) == 0) {
            SnapshotSessionSource *sess = calloc(1, sizeof(*sess));
            int grouped = sess ? snapshot_session_read_source(&src, sess) : -LINUX_ENOMEM;
            uint64_t offset = 0;
            uint64_t msize = src.size;
            if (grouped == 1 && index < sess->session.members) {
                offset = sess->member_span[index].offset;
                msize = sess->member_span[index].size;
            }
            if (grouped >= 0 && (!grouped || index < sess->session.members)) {
                size_t probe = msize < 512 ? (size_t)msize : 512;
                unsigned char buf[512];
                if (probe >= 32 && src.read(src.context, offset, probe, buf) == 0)
                    error = kernel_snapshot_machine(buf, probe, machine);
            }
            snapshot_session_source_release(sess);
            free(sess);
            snapshot_source_http_destroy(hsrc);
        }
        free(hsrc);
        return error;
    }
    const void *data;
    size_t size;
    if (windows_snapshot_open_file(file, &data, &size)) return -LINUX_EIO;
    SnapshotSession session;
    int grouped = snapshot_session_read(data, size, &session);
    int error = -LINUX_EINVAL;
    if (grouped >= 0 && (!grouped || index < session.members)) {
        SnapshotReader image = grouped ? session.member[index].image : (SnapshotReader){.data = data, .size = size};
        error = kernel_snapshot_machine(image.data + image.position, image.size - image.position, machine);
    }
    UnmapViewOfFile(data);
    return error;
}

const char *windows_snapshot_restore_member(HANDLE file, const char *restore_url, int restore_lazy,
                                     unsigned index, const WindowsSnapshotProcess *process, const char *remap,
                                     const GuestIsaTranslator *translator,
                                     int (*thread)(KernelSnapshotRestore *restore,
                                                   const KernelSnapshotThreadRecord *record, KernelTask **task),
                                     const KernelSnapshotRestoredThreads *threads, GuestIsaPolicy *isa,
                                     char *message, size_t capacity) {
    GuestCpuModel host;
    if (guest_cpu_host(process->process->machine, &host)) {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        return "cannot read the host CPU's features";
    }
    WindowsImage *image = process->image;
    MmSpace space = windows_memory_space(&image->memory, &image->allocations);

    if (restore_url || restore_lazy) {
        SnapshotSource *src = calloc(1, sizeof(*src));
        SnapshotSessionSource *sess_src = calloc(1, sizeof(*sess_src));
        SnapshotHttpSource *hsrc = NULL;
        SnapshotPostCopySource *pcsrc = NULL;
        Win32SnapshotFileSource *fsrc = NULL;
        if (!src || !sess_src) {
            free(src); free(sess_src);
            if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
            return "out of memory for snapshot restore";
        }
        if (restore_url && !strncmp(restore_url, "tcp://", 6)) {
            pcsrc = calloc(1, sizeof(*pcsrc));
            char pc_err[256] = {0};
            if (!pcsrc || win32_postcopy_connect_tcp(restore_url, src, pcsrc, pc_err, sizeof(pc_err)) < 0) {
                snprintf(message, capacity, "%s", pc_err[0] ? pc_err : "cannot connect to postcopy server");
                free(pcsrc); free(src); free(sess_src);
                if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
                return message;
            }
            if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        } else if (restore_url) {
            hsrc = calloc(1, sizeof(*hsrc));
            int allow_http = strncmp(restore_url, "http://", 7) == 0;
            if (!hsrc || snapshot_source_http_init(src, hsrc, NULL, restore_url, allow_http) < 0) {
                snprintf(message, capacity, "cannot open remote snapshot: %s",
                         hsrc && hsrc->last_error[0] ? hsrc->last_error : restore_url);
                if (hsrc) snapshot_source_http_destroy(hsrc);
                free(hsrc); free(src); free(sess_src);
                if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
                return message;
            }
            if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        } else {
            fsrc = calloc(1, sizeof(*fsrc));
            if (!fsrc || win32_snapshot_source_file_init(src, fsrc, file) < 0) {
                free(fsrc); free(src); free(sess_src);
                CloseHandle(file);
                return "cannot open snapshot file for lazy restore";
            }
        }
        int grouped = snapshot_session_read_source(src, sess_src);
        if (grouped < 0 || (grouped && (!windows_checkpoint || index >= sess_src->session.members))) {
            snapshot_session_source_release(sess_src);
            free(sess_src);
            if (hsrc) { snapshot_source_http_destroy(hsrc); free(hsrc); }
            if (pcsrc) { snapshot_postcopy_client_destroy(pcsrc); free(pcsrc); }
            if (fsrc) { CloseHandle(fsrc->handle); free(fsrc); }
            free(src);
            return "invalid session snapshot or unsupported snapshot format";
        }

        SnapshotLazy *lazy = NULL;
        Win32SnapshotLazyHost *lazy_host = NULL;
        SnapshotLazyOps *lazy_ops = NULL;
        SnapshotSequentialPrefetch *ps = NULL;
        SnapshotPrefetchPolicy *pp = NULL;
        if (restore_lazy) {
            lazy = calloc(1, sizeof(*lazy));
            lazy_host = calloc(1, sizeof(*lazy_host));
            lazy_ops = calloc(1, sizeof(*lazy_ops));
            if (!lazy || !lazy_host || !lazy_ops ||
                win32_snapshot_lazy_host_init(lazy_host, &image->memory, lazy_ops) < 0) {
                if (lazy_host) win32_snapshot_lazy_host_destroy(lazy_host);
                free(lazy); free(lazy_host); free(lazy_ops);
                snapshot_session_source_release(sess_src);
                free(sess_src);
                if (hsrc) { snapshot_source_http_destroy(hsrc); free(hsrc); }
                if (fsrc) { CloseHandle(fsrc->handle); free(fsrc); }
                free(src);
                return "cannot initialize Win32 lazy snapshot pager";
            }
            snapshot_lazy_init(lazy, &image->memory, src, lazy_ops, lazy_host, 0);
            if (pcsrc) {
                snapshot_lazy_set_on_drained(lazy, snapshot_postcopy_on_drained, pcsrc);
            } else if (restore_url) {
                (void)snapshot_lazy_set_primary_ref(lazy, restore_url, hsrc ? hsrc->etag : "");
                ps = calloc(1, sizeof(*ps));
                pp = calloc(1, sizeof(*pp));
                if (ps && pp) {
                    snapshot_prefetch_sequential_init(ps, UINT64_C(1) << 20, pp);
                    snapshot_lazy_set_policies(lazy, pp, NULL);
                } else {
                    free(ps); free(pp);
                    ps = NULL; pp = NULL;
                }
            }
        }

        uint64_t m_offset = grouped ? sess_src->member_span[index].offset : 0;
        uint64_t m_size = grouped ? sess_src->member_span[index].size : src->size;
        SnapshotSubSource sub;
        SnapshotSource member_src;
        snapshot_source_sub_init(&member_src, &sub, src, m_offset, m_size);
        KernelSnapshotDeviceInbox dev_inbox;
        kernel_snapshot_device_inbox_init(&dev_inbox);
        KernelSnapshotRestore restore = {
            .process = process->process, .files = process->files, .memory = &space, .proc = process->proc,
            .epolls = windows_events_registry(), .block = &kernel_block_hooks, .host_cpu = &host,
            .translator = translator, .host_kinds = windows_file_snapshot_kinds,
            .host_kind_count = sizeof(windows_file_snapshot_kinds) / sizeof(windows_file_snapshot_kinds[0]),
            .remap = remap, .thread = thread, .session = grouped ? &sess_src->session : NULL,
            .share_file = grouped ? share_description : NULL,
            .host = grouped ? windows_checkpoint : NULL,
            .process_host = GetCurrentProcessId(),
            .required_pid = grouped ? (int32_t)sess_src->member_span[index].pid : 0,
            .open_base_source = snapshot_http_open_base_source,
            .extra_section = win32_extra_section_cb,
            .extra_section_ctx = &dev_inbox,
            .lazy = lazy, .prefault_threads = !restore_url, .source_base = m_offset};
        int error = 0;
        if (grouped && index) {
            KernelProcessTable *table = kernel_process_table(process->process);
            if (!table || kernel_ptable_set_host(table, restore.required_pid, restore.process_host, 0))
                error = kernel_snapshot_fail(restore.message, sizeof(restore.message), -LINUX_EIO,
                                             "cannot bind the session member to its worker");
            else
                table->self = restore.required_pid;
        }
        if (!error) error = kernel_snapshot_restore_source(&restore, grouped ? &member_src : src);
        if (!error && lazy && win32_snapshot_lazy_start(lazy_host, lazy, pcsrc ? 1 : 0) < 0)
            error = kernel_snapshot_fail(restore.message, sizeof(restore.message), -LINUX_EAGAIN,
                                         "cannot start Win32 lazy snapshot pager");
        if (!error && !threads->count)
            error = kernel_snapshot_fail(restore.message, sizeof(restore.message), -LINUX_EINVAL, "the snapshot has no thread");
        if (!error && (!grouped || index == 0) && process->restore_devices)
            error = process->restore_devices(&dev_inbox, &restore);
        kernel_snapshot_device_inbox_destroy(&dev_inbox);
        if (!error) {
            *process->cpu = restore.cpu;
            *isa = restore.isa;
        }
        kernel_snapshot_restore_release(&restore);
        snapshot_session_source_release(sess_src);
        free(sess_src);
        if (!restore_lazy || error) {
            if (lazy) { snapshot_lazy_destroy(lazy); free(lazy); }
            if (lazy_host) { win32_snapshot_lazy_host_destroy(lazy_host); free(lazy_host); }
            free(lazy_ops); free(ps); free(pp);
            if (hsrc) { snapshot_source_http_destroy(hsrc); free(hsrc); }
            if (pcsrc) { snapshot_postcopy_client_destroy(pcsrc); free(pcsrc); }
            if (fsrc) { CloseHandle(fsrc->handle); free(fsrc); }
            free(src);
        }
        if (error) {
            snprintf(message, capacity, "cannot restore the snapshot: %s", restore.message);
            return message;
        }
        image->brk_start = restore.brk_start;
        image->brk = restore.brk;
        const GuestRegion *stack = &image->memory.stack;
        windows_allocations_keep(&image->memory, &image->allocations, stack->start.value, stack->size);
        return adopt_program(process->proc, &process->program->exec);
    }

    const void *data;
    size_t size;
    int opened = windows_snapshot_open_file(file, &data, &size);
    CloseHandle(file);
    if (opened) return "cannot read the snapshot";
    SnapshotSession session;
    int grouped = snapshot_session_read(data, size, &session);
    if (grouped < 0 || (grouped && (!windows_checkpoint || index >= session.members))) {
        UnmapViewOfFile(data);
        return "invalid session snapshot or unsupported snapshot format";
    }
    SnapshotReader member_image = grouped ? session.member[index].image : (SnapshotReader){.data = data, .size = size};
    KernelSnapshotDeviceInbox dev_inbox;
    kernel_snapshot_device_inbox_init(&dev_inbox);
    KernelSnapshotRestore restore = {
        .process = process->process, .files = process->files, .memory = &space, .proc = process->proc,
        .epolls = windows_events_registry(), .block = &kernel_block_hooks, .host_cpu = &host,
        .translator = translator, .host_kinds = windows_file_snapshot_kinds,
        .host_kind_count = sizeof(windows_file_snapshot_kinds) / sizeof(windows_file_snapshot_kinds[0]),
        .remap = remap, .thread = thread, .session = grouped ? &session : NULL,
        .share_file = grouped ? share_description : NULL,
        .host = grouped ? windows_checkpoint : NULL,
        .process_host = GetCurrentProcessId(),
        .open_base_source = snapshot_http_open_base_source,
        .extra_section = win32_extra_section_cb,
        .extra_section_ctx = &dev_inbox,
        .required_pid = grouped ? (int32_t)session.member[index].pid : 0};
    if (grouped && index) {
        KernelProcessTable *table = kernel_process_table(process->process);
        if (!table || kernel_ptable_set_host(table, restore.required_pid, restore.process_host, 0)) {
            kernel_snapshot_device_inbox_destroy(&dev_inbox);
            UnmapViewOfFile(data);
            return "cannot bind the session member to its worker";
        }
        table->self = restore.required_pid;
    }
    int error = kernel_snapshot_restore(&restore, member_image.data, member_image.size);
    if (!error && !threads->count)
        error = kernel_snapshot_fail(restore.message, sizeof(restore.message), -LINUX_EINVAL, "the snapshot has no thread");
    if (!error && (!grouped || index == 0) && process->restore_devices)
        error = process->restore_devices(&dev_inbox, &restore);
    kernel_snapshot_device_inbox_destroy(&dev_inbox);
    if (!error) {
        *process->cpu = restore.cpu;
        *isa = restore.isa;
    }
    kernel_snapshot_restore_release(&restore);
    UnmapViewOfFile(data);
    if (error) {
        snprintf(message, capacity, "cannot restore the snapshot: %s", restore.message);
        return message;
    }
    image->brk_start = restore.brk_start;
    image->brk = restore.brk;
    const GuestRegion *stack = &image->memory.stack;
    windows_allocations_keep(&image->memory, &image->allocations, stack->start.value, stack->size);
    return adopt_program(process->proc, &process->program->exec);
}

