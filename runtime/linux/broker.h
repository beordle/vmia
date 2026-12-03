#ifndef ELF_RUNTIME_LINUX_BROKER_H
#define ELF_RUNTIME_LINUX_BROKER_H

// The Linux worker's instance broker (refactor/13-broker.md, core/broker.h): a host process that
// elfrun-linux forks before the instance's first guest process, and that stays what the caller
// started and waits for. It is the host's child subreaper, so every process of the instance stays
// its descendant, and that is what makes a host process a member. Members reach it on a
// SOCK_SEQPACKET socket that they all inherit; the host attaches each request's sender
// (SCM_CREDENTIALS). It takes a member's descriptor with pidfd_getfd, which Yama's ptrace scope 1
// allows to an ancestor.
//
// When guest pid 1 ends, the instance ends: the broker closes its end of the channel, which ends
// every member (linux_broker_watch), kills the members it knows of, reaps, and exits as pid 1
// did. When the broker ends, the members end the same way.

#include "../core/instance.h"

// Makes the broker for the instance whose shared memory is `shared`, which this function formats,
// and the table's host part `table_host`. Returns in the child, which goes on as the instance's
// first guest process (a member, with its channel set up and watched); the broker itself never
// returns. Ends the process with a message when the host refuses.
void linux_broker_start(KernelInstanceShared *shared, const KernelProcessTableHost *table_host);

// Starts this member's watch of the broker, on a thread of its own: the process ends when the
// broker does. A fork child calls it again, since threads do not survive fork.
void linux_broker_watch(void);

// Instance.import_handle (core/instance.h) for a member.
int linux_broker_import(Instance *instance, int32_t from, int64_t handle, int64_t *out);
// Instance.memory_object for a member: the broker keeps the instance's memory objects (memfds).
int linux_broker_object(Instance *instance, KernelObjectOperation operation, uint64_t key, uint64_t capacity,
                        int64_t *out);

#endif
