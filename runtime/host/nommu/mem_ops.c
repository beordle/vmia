#include "host/nommu/mem_ops.h"
#include "core/fd/files.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/task/task.h"
#include "host/nommu/map_file.h"
#include "host/nommu/paged_space.h"

#include <stddef.h>

_Static_assert(offsetof(NommuSpace, memory) == 0, "NommuSpace.memory must be first for zero-cost cast");

static NommuSpace *space_of_task(KernelTask *task) {
    return (NommuSpace *)task->process->memory;
}

static int64_t mem_map(KernelTask *task, const uint64_t args[6]) {
    enum { MAP_ANONYMOUS = 0x20 };
    MmSpace view = nommu_space_view(space_of_task(task));
    if (args[3] & MAP_ANONYMOUS) return mm_map(&view, args, NULL);
    GuestFileDescription *file = guest_fd_file(task->process->files->table, (int)(uint32_t)args[4]);
    if (!file) return -LINUX_EBADF;
    return nommu_map_open_file(&view, guest_file_resource(file), args, mm_file_mapping(file, args[5]));
}

static int64_t map_file(KernelTask *task, const GuestFdResource *file, const uint64_t args[6]) {
    MmSpace view = nommu_space_view(space_of_task(task));
    return nommu_map_open_file(&view, file, args, (GuestMapping){0});
}

static int64_t mem_unmap(KernelTask *task, uint64_t addr, uint64_t len) {
    MmSpace view = nommu_space_view(space_of_task(task));
    return mm_unmap(&view, addr, len);
}

static int64_t mem_protect(KernelTask *task, uint64_t addr, uint64_t len, uint64_t prot) {
    MmSpace view = nommu_space_view(space_of_task(task));
    return mm_protect(&view, addr, len, prot);
}

static int64_t mem_remap(KernelTask *task, const uint64_t args[6]) {
    MmSpace view = nommu_space_view(space_of_task(task));
    return mm_remap(&view, args);
}

static int64_t mem_advise(KernelTask *task, uint64_t addr, uint64_t len, uint64_t advice) {
    MmSpace view = nommu_space_view(space_of_task(task));
    return mm_advise(&view, addr, len, advice);
}

static int64_t mem_mincore(KernelTask *task, uint64_t addr, uint64_t len, uint64_t vec) {
    MmSpace view = nommu_space_view(space_of_task(task));
    return mm_mincore(&view, addr, len, vec);
}

static int64_t mem_sync(KernelTask *task, uint64_t addr, uint64_t len, uint64_t flags) {
    MmSpace view = nommu_space_view(space_of_task(task));
    return mm_sync(&view, addr, len, flags);
}

static uint64_t mem_brk(KernelTask *task, uint64_t addr) {
    NommuSpace *space = space_of_task(task);
    MmSpace view = nommu_space_view(space);
    return mm_brk(&view, space->brk_start, &space->brk, addr);
}

const HostMem nommu_host_mem = {
    .map = mem_map,
    .map_file = map_file,
    .unmap = mem_unmap,
    .protect = mem_protect,
    .remap = mem_remap,
    .advise = mem_advise,
    .mincore = mem_mincore,
    .sync = mem_sync,
    .brk = mem_brk,
};
