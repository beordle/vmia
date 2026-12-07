#ifndef VMIA_POSIX_KERNEL_THREAD_H
#define VMIA_POSIX_KERNEL_THREAD_H

// HostThread.start (core/host.h) on a POSIX host: a detached thread, every signal blocked, so that
// the host delivers none of the guest's to it.
int posix_kernel_thread_start(void (*run)(void *argument), void *argument);

#endif
