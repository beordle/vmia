#ifndef ELF_RUNTIME_DARWIN_FD_EVENTS_H
#define ELF_RUNTIME_DARWIN_FD_EVENTS_H

#include <pthread.h>
#include "../core/guest.h"

int64_t darwin_timerfd_create(uint64_t clock, uint64_t flags);
int64_t darwin_timerfd_get(int fd, uint64_t output);
int64_t darwin_timerfd_set(int fd, uint64_t flags, uint64_t input, uint64_t previous);
extern const GuestFdEventOps darwin_fd_events;

void darwin_fd_events_init(GuestFdTable *files, GuestMemory *memory, pthread_mutex_t *process_lock);
void darwin_fd_events_after_fork(void);
int darwin_event_resource(GuestFdResource resource);
int darwin_event_fds_active(void);
int darwin_event_flags(GuestFdResource resource);
uint64_t darwin_event_take_interrupted_poll_deadline(void);
int darwin_event_counter_save(GuestFdResource, uint64_t *value, uint32_t *flags);
int darwin_event_counter_restore(uint64_t value, unsigned flags, GuestFdResource *);
int64_t darwin_event_io(GuestFdResource resource, GuestAddress address, size_t size, int writing);

#endif
