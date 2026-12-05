#ifndef VMIA_LINUX_RUNTIME_H
#define VMIA_LINUX_RUNTIME_H

#include "../bundle/tar.h"
#include "../core/waiter.h"
#include <stdbool.h>

typedef struct {
    uint64_t device, inode, size, mtime_sec, mtime_nsec, ctime_sec, ctime_nsec;
} LinuxBundleIdentity;

typedef enum { LINUX_PAGER_DEFAULT, LINUX_PAGER_USERFAULTFD, LINUX_PAGER_PORTABLE } LinuxPager;

typedef struct {
    const char *checkpoint_output, *restore_input;
    LinuxBundleIdentity bundle;
    LinuxPager pager;
    bool eager_restore;
    bool session;
} LinuxLaunch;

int vmia_linux_run(const VmTar *tar, char **argv, const LinuxLaunch *launch);

extern const KernelBlockHooks vmia_linux_block_hooks;

#endif
