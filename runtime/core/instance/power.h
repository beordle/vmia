#ifndef VMIA_CORE_POWER_H
#define VMIA_CORE_POWER_H
#include <stdint.h>
#include <stdatomic.h>

enum { KERNEL_WAKE_SOURCES = 128, KERNEL_WAKE_NAME = 256 };
typedef struct {
    char name[KERNEL_WAKE_NAME];
    uint64_t events, activations, expirations, changed, total, longest, deadline;
    int active;
} KernelWakeSource;

typedef struct {
    uint32_t uid, gid, mode;
    int changed;
} KernelAttribute;

typedef struct {
    _Atomic uint32_t lock;
    KernelAttribute attributes[2];
    unsigned count;
    KernelWakeSource sources[KERNEL_WAKE_SOURCES];
} KernelPower;
#endif
