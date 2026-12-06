#ifndef VMIA_CORE_DARWIN_SYSCALL_H
#define VMIA_CORE_DARWIN_SYSCALL_H

#include "core/guest.h"
#include "abi/darwin/bootstrap.h"
#include "abi/darwin/wire.h"

struct DarwinSemaphoreWait;
struct DarwinWorkqueueWait;
enum { DARWIN_PORT_RECEIVE, DARWIN_PORT_SEMAPHORE, DARWIN_PORT_VOUCHER, DARWIN_PORT_SERVICE, DARWIN_PORT_THREAD };

typedef struct {
    uint64_t pc, sp, tls, registers[6];
} DarwinThreadStart;

typedef struct {
    uint64_t stack_bottom, pthread;
    uint32_t self_port, special_reply_port, priority, voucher;
} DarwinAbiThread;

typedef struct {
    DarwinKevent event;
    unsigned enabled, pending, subscribed_notes;
} DarwinWorkqueueEvent;

typedef struct {
    uint64_t pthread_entry, workqueue_entry;
    DarwinPthreadRegistration registration;
    DarwinWorkqueueConfig config;
    unsigned pthread_size, opened, workers;
    unsigned memory_pressure_started;
    uint32_t pending[2][7];
    struct DarwinWorkqueueWait *idle;
    DarwinWorkqueueEvent events[32];
} DarwinWorkqueue;

typedef struct {
    int (*sysctl_mib)(const char *name, int *mib, size_t *count);
    int (*sysctl_read)(const char *name, void *data, size_t *size);
    int (*host_priorities)(int32_t result[8]);
    int (*timebase)(uint32_t result[2]);
    void (*entropy)(void *data, size_t size);
    int (*register_signature)(const GuestMemory *memory, int fd, uint64_t address);
    int (*root_device_status)(uint64_t *status);
    int (*map_shared_cache)(GuestMemory *memory, const uint64_t args[6], uint64_t *base);
    void (*unlock_before_wait)(void);
    void (*lock_after_wait)(void);
    int (*display_service_lookup)(enum DarwinDisplayService service, uint32_t *endpoint);
    int (*windowserver_connect)(uint32_t server, uint32_t *endpoint);
    void (*service_release)(uint32_t endpoint);
    int (*thread_start)(struct KernelTask *parent, const DarwinThreadStart *start,
                        const DarwinAbiThread *thread);
    int (*memory_pressure_subscribe)(void);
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
    uint32_t last_activity_id;
    uint8_t executable_uuid[16];
    DarwinRestartableRange restartable[64];
    DarwinPort ports[64];
    DarwinWorkqueue workqueue;
} DarwinAbiState;

GuestSyscallResult kernel_darwin_syscall(struct KernelTask *task, const GuestHost *host,
                                        const DarwinHost *darwin,
                                        int64_t number, const uint64_t args[8], uint64_t *tls,
                                        DarwinThreadStart *continuation);
int darwin_abi_errno(int error);
void kernel_darwin_reset(DarwinAbiState *state, const DarwinHost *darwin);
uint32_t kernel_darwin_thread_port(DarwinAbiState *state);
void kernel_darwin_discard_thread_port(DarwinAbiState *state, uint32_t name);
int kernel_darwin_voucher_valid(DarwinAbiState *state, uint32_t name);

#endif
