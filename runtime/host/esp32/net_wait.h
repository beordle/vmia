#ifndef ELF_RUNTIME_HOST_ESP32_NET_WAIT_H
#define ELF_RUNTIME_HOST_ESP32_NET_WAIT_H

#include "core/sched/sched.h"

#include <stddef.h>
#include <stdint.h>

// Waits up to `timeout_us` microseconds until one of the parked lwIP sockets in `natives` is
// ready, signalling ready blockers. Returns >= 0 (number of blockers woken) if at least one
// socket was watched, or -1 if `natives` contains no lwIP sockets (caller handles timer sleep).
int esp32_net_wait(const KernelSchedNative *natives, size_t count, int64_t timeout_us);

// Formats lwIP's configured DNS server `index` (0 or 1) as a dotted IP string into `buf`.
// Returns 1 if a non-empty DNS server is configured, 0 otherwise.
int esp32_net_dns_server(int index, char *buf, size_t cap);

#endif
