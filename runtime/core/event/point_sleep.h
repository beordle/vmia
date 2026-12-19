#ifndef VMIA_CORE_EVENT_POINT_SLEEP_H
#define VMIA_CORE_EVENT_POINT_SLEEP_H

// One thread's sleep on a wake point of the instance's (core/event/wake.h): watched before the
// first look, so that a change between the look and the sleep is not missed. What System V IPC,
// POSIX message queues and netlink sockets wait on.
//
// Where the call may park (core/event/park.h), the sleep is on the heap and waits through the
// park's wait, added to its watch before the first look as a sleeping waiter is. Instead of
// sleeping the call parks, and runs again from the start once woken: a call that sleeps so looks
// at what it waits for afresh each time. The park keeps the sleep until then; `release`, when set,
// is called as the park lets go of it (semop's record of a parked waiter).
//
// A caller with more to keep while parked embeds a KernelPointSleep as the first member of its own
// structure and passes that structure's size: the heap's sleep is that large.

#include "core/event/waiter.h"
#include "core/event/wake.h"

#include <stddef.h>
#include <stdint.h>

struct KernelTask;
struct KernelParkWait;

typedef struct KernelPointSleep {
    KernelWakeWatch watch;
    KernelWaiter waiter; // sleeping: on `blocker`
    KernelThreadBlocker blocker;
    KernelWake *wake;
    KernelWakePoint *point;
    struct KernelParkWait *wait; // parking: the park's wait on `watch`
    int parked;                  // the park keeps it (kernel_point_sleep_wait returned KERNEL_PARK)
    void (*release)(struct KernelPointSleep *sleep); // a parked sleep's, as the park lets go of it
} KernelPointSleep;

// The sleep of `task`'s call (NULL: none, it sleeps) on `point`; `stack` (of `size` bytes, the
// caller's structure) is where it sleeps if it does not park. The rest of the caller's structure
// is zero.
KernelPointSleep *kernel_point_sleep_begin(KernelWake *wake, KernelWakePoint *point, struct KernelTask *task,
                                           KernelPointSleep *stack, size_t size);
// Before each look at what the sleeper waits for.
void kernel_point_sleep_arm(KernelPointSleep *sleep);
// Sleeps until woken (0), `deadline` (monotonic; < 0 for none: -ETIMEDOUT after it) or a signal
// (-EINTR). The task's locks go meanwhile. A parking one parks instead (KERNEL_PARK).
int64_t kernel_point_sleep_wait(KernelPointSleep *sleep, struct KernelTask *task, int64_t deadline);
// After the last look, whatever the result; a parked sleep is the park's to let go of.
void kernel_point_sleep_end(KernelPointSleep *sleep, const KernelPointSleep *stack);

#endif
