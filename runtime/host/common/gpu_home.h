#ifndef ELF_RUNTIME_HOST_COMMON_GPU_HOME_H
#define ELF_RUNTIME_HOST_COMMON_GPU_HOME_H

// A GPU's backend that only one host thread may call (a WebGL2 context is its worker's; core/host_gpu.h),
// for guest threads on every worker. As a virtio-gpu's queue, whose other end is a device: what a
// driver asks and needs no answer to (a submission, a resource or a context made, attached or let go
// of) waits here, called elsewhere, until the home thread has its turn, and the driver's thread goes on
// meanwhile. All is carried out in the order it was asked, so a resource's number may be given again as
// soon as it was let go of. A submission's fence retires when it was carried out; an error of what
// waited is not the guest's to see, as on Linux, and its fence retires too.
//
// What has an answer (capability sets, blobs, transfers) is asked at home only, after all that waits:
// the worker takes the calls of kernel_gpu_ioctl_answers there.

#include "core/host_gpu.h"

typedef struct HostGpuHome HostGpuHome;

typedef struct {
    int (*at_home)(void);
    void (*wanted)(void);              // called elsewhere: something waits for the home thread
    void (*retired)(void *context);    // called at home: a fence retired that waited (kernel_gpu_fence_signal)
    void *context;
} HostGpuHomeThread;

// `inner` (copied) is called only where at_home() says so. NULL without memory.
HostGpuHome *host_gpu_home_new(const HostGpu *inner, const HostGpuHomeThread *thread);
void host_gpu_home_free(HostGpuHome *home);
const HostGpu *host_gpu_home_gpu(HostGpuHome *home);
// Carries out what waits. At home: between two turns, and before anything that looks at what the
// guest drew (a window's picture, a snapshot).
void host_gpu_home_settle(HostGpuHome *home);
// At home: looks for what the backend finished by itself since.
void host_gpu_home_look(HostGpuHome *home);
// Whether so much waits that who asks for more should carry it out itself, at home.
int host_gpu_home_full(HostGpuHome *home);

#endif
