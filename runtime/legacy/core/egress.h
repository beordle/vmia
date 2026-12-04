#ifndef VMIA_CORE_EGRESS_H
#define VMIA_CORE_EGRESS_H

#include <stddef.h>
#include <stdint.h>

#define VMIA_PROXY_ENV "VMIA_PROXY"
#define VMIA_PROXY_WORKER_ENV "VMIA_INTERNAL_PROXY"
enum { VMIA_PROXY_URL_SIZE = 80 };

struct sockaddr;

typedef struct {
    uint64_t deadline_ms;
    unsigned char request[22];
    unsigned char bytes[257];
    unsigned short offset, length;
    unsigned char request_length, phase;
    int error;
} VmiaEgressDial;

int vmia_egress_configure(const char *url);
const char *vmia_egress_proxy(void);
int vmia_egress_local(const struct sockaddr *address, size_t size);
int vmia_egress_datagram(struct sockaddr *address, size_t size);
int vmia_egress_begin(uintptr_t socket, int family, const struct sockaddr *destination,
                      size_t size, VmiaEgressDial *dial, unsigned timeout_ms);
int vmia_egress_step(uintptr_t socket, VmiaEgressDial *dial);
short vmia_egress_events(const VmiaEgressDial *dial);
int vmia_egress_remaining(const VmiaEgressDial *dial);
int vmia_egress_wait(uintptr_t socket, short events, int milliseconds);
uintptr_t vmia_egress_open(const struct sockaddr *destination, size_t size, unsigned timeout_ms);

#endif
