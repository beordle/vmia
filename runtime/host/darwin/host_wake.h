#ifndef VMIA_DARWIN_HOST_WAKE_H
#define VMIA_DARWIN_HOST_WAKE_H

#include "core/event/wake.h"

// Waking a thread of another host process through a word in memory both map (core/event/wake.h):
// __ulock's shared waits, as the signal mailbox's (host/darwin/signal_mailbox.c), and a relay
// thread that takes no host signal.
const KernelWakeHost *darwin_wake_host(void);

#endif
