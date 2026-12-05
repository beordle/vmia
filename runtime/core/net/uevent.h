#ifndef VMIA_CORE_NET_UEVENT_H
#define VMIA_CORE_NET_UEVENT_H

#include "core/event/wake.h"

#include <stdatomic.h>
#include <stdint.h>

// Instance-local datagrams published by the guest device manager. Live queued
// messages, like kernel hotplug notifications, are not checkpoint state.
enum { KERNEL_UDEV_PACKETS = 16, KERNEL_UDEV_MESSAGE_MAX = 8192 };
typedef struct {
    uint32_t port, pid, destination, length;
    unsigned char bytes[KERNEL_UDEV_MESSAGE_MAX];
} KernelUdevPacket;

typedef struct {
    _Atomic uint32_t lock;
    KernelWakePoint changed;
    uint64_t head;
    uint32_t next_port;
    KernelUdevPacket packets[KERNEL_UDEV_PACKETS];
} KernelUevents;

#endif
