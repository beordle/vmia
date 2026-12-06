#ifndef VMIA_CORE_DARWIN_SYSCALL_H
#define VMIA_CORE_DARWIN_SYSCALL_H

#include "core/guest.h"
#include "abi/darwin/bootstrap.h"
#include "abi/darwin/wire.h"

struct DarwinSemaphoreWait;
enum { DARWIN_PORT_RECEIVE, DARWIN_PORT_SEMAPHORE, DARWIN_PORT_VOUCHER, DARWIN_PORT_SERVICE };

typedef struct {
    int (*sysctl_mib)(const char *name, int *mib, size_t *count);
    int (*sysctl_read)(const char *name, void *data, size_t *size);
    int (*host_priorities)(int32_t result[8]);
    int (*timebase)(uint32_t result[2]);
    void (*entropy)(void *data, size_t size);
    int (*register_signature)(const GuestMemory *memory, int fd, uint64_t address);
    int (*map_shared_cache)(GuestMemory *memory, const uint64_t args[6], uint64_t *base);
    void (*unlock_before_wait)(void);
    void (*lock_after_wait)(void);
    int (*display_service_lookup)(enum DarwinDisplayService service, uint32_t *endpoint);
    int (*windowserver_connect)(uint32_t server, uint32_t *endpoint);
    void (*service_release)(uint32_t endpoint);
} DarwinHost;

// The guest name and rights are owned by VMIA. Only service entries carry an opaque host endpoint.
typedef struct {
    uint64_t guard;
    uint32_t name, options, queue_limit, send_refs;
    uint32_t kind;
    uint32_t endpoint, sequence;
    enum DarwinDisplayService service;
    int32_t count;
    struct DarwinSemaphoreWait *waiters;
} DarwinPort;

typedef struct {
    uint64_t shared_cache_base;
    uint32_t next_port, host_refs, bootstrap_refs;
    uint32_t clock_refs[2];
    uint32_t restartable_count;
    uint32_t special_reply_port;
    uint32_t last_activity_id;
    uint8_t executable_uuid[16];
    DarwinRestartableRange restartable[64];
    DarwinPort ports[64];
} DarwinAbiState;

GuestSyscallResult kernel_darwin_syscall(struct KernelTask *task, const GuestHost *host,
                                        const DarwinHost *darwin,
                                        int64_t number, const uint64_t args[8], uint64_t *tls);
int darwin_abi_errno(int error);
void kernel_darwin_reset(DarwinAbiState *state, const DarwinHost *darwin);

#endif
