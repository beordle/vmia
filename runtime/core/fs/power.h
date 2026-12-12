#ifndef VMIA_CORE_FS_POWER_H
#define VMIA_CORE_FS_POWER_H
#include "core/fs/fs.h"
struct KernelFsType;
extern const struct KernelFsType kernel_debugfs_type;
int kernel_power_open(const void *nodes, const char *path, uint64_t flags, KernelOpened *out);
int kernel_power_stat(const char *path, KernelStat *out);
int kernel_power_chmod(void *fs, KernelFsNode dir, const char *path, uint32_t mode, int nofollow);
int kernel_power_chown(void *fs, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid,
                       uint32_t mode, int nofollow);
#endif
