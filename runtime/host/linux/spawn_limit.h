#ifndef VMIA_HOST_LINUX_SPAWN_LIMIT_H
#define VMIA_HOST_LINUX_SPAWN_LIMIT_H

// Every guest thread is a host thread and every guest process a host process, so the host's limits
// on their number are the guest's too, and one instance can meet a limit that others used up.
// The guest gets Linux's own answer, EAGAIN; whoever runs the instance is told what to look at.

// Says on standard error, once in a host process and the ones forked from it afterwards, which
// limits make the host refuse a thread or a process, when `error` (a positive errno of the host's,
// from fork or pthread_create) is the one they give. Another error is the caller's to report.
// Takes no lock, opens no file (a caged worker may not) and keeps errno.
void linux_spawn_limit_report(int error);

#endif
