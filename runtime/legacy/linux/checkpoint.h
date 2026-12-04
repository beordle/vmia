#ifndef VMIA_LINUX_CHECKPOINT_H
#define VMIA_LINUX_CHECKPOINT_H

#include "filesystem.h"
#include "memory.h"
#include "registers.h"
#include "runtime.h"

typedef struct {
    LinuxGuestRegisters registers;
    uint64_t signal_mask;
    uint32_t umask, stdio_mask, cmdline_len;
    char cwd[KERNEL_VFS_PATH_MAX];
    char state_path[KERNEL_VFS_PATH_MAX];
    char exe_path[KERNEL_VFS_PATH_MAX];
    char cmdline[sizeof(((KernelVfs *)0)->cmdline)];
    LinuxXsaveState xsave;
} LinuxCheckpointState;

int linux_checkpoint_save(const char *path, GuestMachine machine, const LinuxBundleIdentity *bundle,
                          uintptr_t arena, const LinuxMemory *memory, const LinuxCheckpointState *state);
int linux_checkpoint_load(const char *path, GuestMachine machine, const LinuxBundleIdentity *bundle,
                          size_t page, bool eager, uintptr_t *arena, LinuxMemory *memory,
                          LinuxCheckpointState *state);
bool linux_checkpoint_can_map(int fd);
int linux_checkpoint_restore_region(int fd, uint64_t offset, GuestRegion region, bool lazy, LinuxMemory *memory);

#endif
