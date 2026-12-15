#ifndef ELF_RUNTIME_DARWIN_INSTANCE_SHARED_H
#define ELF_RUNTIME_DARWIN_INSTANCE_SHARED_H

#include "core/instance/broker.h"
#include "core/instance/instance.h"

void darwin_instance_shared_detach(KernelLocalInstance *local);
int darwin_instance_shared_attach(KernelLocalInstance *local, int broker);
// Imports into the table the ends of the instance's processes that the supervisor attests (each
// in its guest parent's worker), and those of processes it no longer has. Takes a lock of its own,
// after the process's.
void darwin_instance_shared_import(KernelLocalInstance *local);
// When `force_reap` is 0, checks shared `death_epoch` lock-free and avoids a synchronous
// JOB_INSTANCE_DEATH_EPOCH call unless `death_epoch` changed. Returns 1 if a retry is needed.
int darwin_instance_shared_import_if_needed(KernelLocalInstance *local, int force_reap);
// Serialize import_lock across host fork(); in child, re-initialize it cleanly.
void darwin_instance_shared_before_fork(void);
void darwin_instance_shared_after_fork_parent(void);
void darwin_instance_shared_forked(void);
// Sleeps until *word is no longer `seen`, at most `timeout_ms` (-1: no limit); a host signal may end
// it early.
void darwin_instance_wait_word(_Atomic uint32_t *word, uint32_t seen, int timeout_ms);
void darwin_instance_ack_exit(int32_t pid, int32_t host, uint64_t identity);
// Host process `host` of the instance ended with `status`, as this worker knows.
void darwin_instance_shared_exited(KernelLocalInstance *local, int32_t host, int status);
// A standalone process has no broker. A managed worker must distinguish that
// from a failed connection to its supervisor, which returns -1.
enum { DARWIN_GPU_STANDALONE = -2 };
int darwin_instance_gpu_connect(void);

#endif
