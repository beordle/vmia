#include "snapshot.h"
#include "broker.h"
#include "control.h"
#include "core/instance/camera.h"
#include "fd_events.h"
#include "host_file.h"
#include "memory.h"
#include "../../core/errno_map.h"
#include "../../core/fs/kernfs.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The process the control channel serves.
static const WindowsSnapshotProcess *served;

// The control thread's task: not one of the process's threads, but it holds the process's locks
// as one would while it stops them and writes the snapshot.
static KernelTask control_task;

static int untouched_pages(void *host, uint64_t start, uint64_t size, unsigned char *map) {
    (void)host;
    return windows_memory_untouched(start, size, map);
}

// WindowsControlHost.take
static int take_snapshot(int (*emit)(void *context, const void *data, size_t size), void *context, char *message,
                         size_t capacity) {
    kernel_current = &control_task; // what the waits it makes let go of
    WindowsImage *image = served->image;
    MmSpace space = windows_memory_space(&image->memory, &image->allocations);
    KernelSnapshotSave save = {
        .process = served->process, .files = served->files, .memory = &space, .brk_start = image->brk_start,
        .brk = image->brk, .cpu = served->cpu, .isa = served->isa, .proc = served->proc,
        .untouched = untouched_pages, .thread_state = served->thread_state};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, emit, context);
    int error = kernel_snapshot_take(&control_task, &save, &writer);
    snapshot_writer_release(&writer);
    if (error) snprintf(message, capacity, "%s", save.message);
    return error;
}

// WindowsControlHost.resume
static void resume_after_snapshot(int end) {
    if (end) {
        kernel_process_exit(served->process, 0);
        ExitProcess(0);
    }
    kernel_snapshot_resume(&control_task);
}

static int set_camera(bool present) {
    kernel_current = &control_task;
    return kernel_camera_set(served->process->instance, present);
}

static const WindowsControlHost control_host = {
    .take = take_snapshot, .resume = resume_after_snapshot, .camera = set_camera,
    .audio = windows_broker_audio_set_attached,
    .select_audio = windows_broker_audio_select,
};

int windows_snapshot_control(HANDLE pipe, const WindowsSnapshotProcess *process) {
    if (pipe == INVALID_HANDLE_VALUE) return 0;
    served = process;
    control_task = (KernelTask){.process = process->process};
    return windows_control_start(pipe, &control_host);
}

// The program, as a fork child takes it: its path, its open file and its arguments, which the
// restore gave /proc/self. NULL, or what failed.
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

const char *windows_snapshot_restore(HANDLE file, const WindowsSnapshotProcess *process, const char *remap,
                                     const GuestIsaTranslator *translator,
                                     int (*thread)(KernelSnapshotRestore *restore,
                                                   const KernelSnapshotThreadRecord *record, KernelTask **task),
                                     const KernelSnapshotRestoredThreads *threads, GuestIsaPolicy *isa,
                                     char *message, size_t capacity) {
    LARGE_INTEGER size;
    HANDLE section = GetFileSizeEx(file, &size) && size.QuadPart
                         ? CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
    const void *data = section ? MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (section) CloseHandle(section);
    CloseHandle(file);
    if (!data) return "cannot read the snapshot";
    GuestCpuModel host;
    if (guest_cpu_host(process->process->machine, &host)) return "cannot read the host CPU's features";
    WindowsImage *image = process->image;
    MmSpace space = windows_memory_space(&image->memory, &image->allocations);
    KernelSnapshotRestore restore = {
        .process = process->process, .files = process->files, .memory = &space, .proc = process->proc,
        .epolls = windows_events_registry(), .block = &kernel_block_hooks, .host_cpu = &host,
        .translator = translator, .host_kinds = windows_file_snapshot_kinds,
        .host_kind_count = sizeof(windows_file_snapshot_kinds) / sizeof(windows_file_snapshot_kinds[0]),
        .remap = remap, .thread = thread};
    int error = kernel_snapshot_restore(&restore, data, (size_t)size.QuadPart);
    if (!error && !threads->count)
        error = kernel_snapshot_fail(restore.message, sizeof(restore.message), -LINUX_EINVAL, "the snapshot has no thread");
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
    // The stack outlives the program, which an execve replaces (windows_image_exec_build).
    const GuestRegion *stack = &image->memory.stack;
    windows_allocations_keep(&image->allocations, stack->start.value, stack->size);
    return adopt_program(process->proc, &process->program->exec);
}
