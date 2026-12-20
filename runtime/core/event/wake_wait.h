#ifndef VMIA_CORE_EVENT_WAKE_WAIT_H
#define VMIA_CORE_EVENT_WAKE_WAIT_H

// A blocking call on state that the instance shares (core/event/wake.h): it tries, and while the
// state is not ready sleeps on the state's wake point until a notification, then tries again. Where
// the call may park (core/event/park.h) it parks instead, its watch kept by the park; else it
// sleeps here, interruptibly.

#include "core/event/wake.h"

#include <stdint.h>

// What the call does: its result, or -LINUX_EAGAIN while the state is not ready.
typedef int64_t (*KernelWakeAttempt)(void *context);

// Runs attempt(context) until it returns something but -LINUX_EAGAIN, the protocol of a waiter
// (wake.h) around each try. Returns that, -LINUX_EINTR (a signal the thread can take), KERNEL_PARK
// (the call runs again once notified) or -LINUX_ENOMEM.
int64_t kernel_wake_wait(KernelWake *wake, KernelWakePoint *point, KernelWakeAttempt attempt, void *context);

#endif
