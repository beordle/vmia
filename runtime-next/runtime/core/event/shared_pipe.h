#ifndef ELF_RUNTIME_CORE_SHARED_PIPE_H
#define ELF_RUNTIME_CORE_SHARED_PIPE_H

#include "core/event/pipe.h"
#include "core/event/wake.h"
#include "core/instance/instance_limits.h"

typedef struct {
    uint32_t head, used;
    uint8_t bytes[KERNEL_PIPE_CAP];
} KernelPipeData;

int64_t kernel_pipe_take(KernelPipeData *data, int writers, void *out, size_t size);
int64_t kernel_pipe_put(KernelPipeData *data, int readers, const void *in, size_t size);

typedef struct {
    uint64_t device, inode;
    uint64_t reader_opens, writer_opens;
    uint32_t readers, writers;
    uint32_t read_generation, write_generation;
    KernelPipeData data;
} KernelSharedFifo;

typedef struct {
    KernelObjectId id;
    uint32_t pipe; // index + 1 while its description exists
    unsigned flags;
} KernelSharedFifoEnd;

typedef struct {
    _Atomic uint32_t lock;
    uint32_t ends_used;
    KernelWakePoint changed;
    KernelSharedFifoEnd ends[KERNEL_OBJECTS];
    KernelSharedFifo pipes[KERNEL_INSTANCE_FIFOS];
} KernelSharedFifos;

struct Instance;
int kernel_shared_fifo_open(struct Instance *instance, uint64_t device, uint64_t inode, unsigned flags,
                            const KernelBlockHooks *block, GuestFdResource *out);
int kernel_shared_fifo_file_id(const GuestFdResource *resource, KernelObjectId *id);
int kernel_shared_fifo_adopt(struct Instance *instance, KernelObjectId id, GuestFdResource *out);
void kernel_shared_fifo_reap(struct Instance *instance);
uint32_t kernel_shared_fifo_ready(struct Instance *instance, KernelObjectId id, uint32_t *read_generation,
                                  uint32_t *write_generation);

#endif
