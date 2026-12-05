#ifndef VMIA_DARWIN_CHECKPOINT_PAGER_STATS_H
#define VMIA_DARWIN_CHECKPOINT_PAGER_STATS_H

#include <stdint.h>

// ARM64 Linux guest ABI in the local Darwin worker; enabled by --pager-stats.
#define VMIA_DARWIN_PAGER_STATS_SYSCALL 0x564d01

typedef struct {
    uint64_t snapshot_faults, snapshot_pages, vm_faults, vm_pageins;
} DarwinPagerStats;

#endif
