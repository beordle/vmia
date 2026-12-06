#ifndef ELF_RUNTIME_DARWIN_INSTANCE_SHARED_H
#define ELF_RUNTIME_DARWIN_INSTANCE_SHARED_H

#include "core/instance/broker.h"
#include "core/instance/instance.h"

int darwin_instance_shared_attach(KernelLocalInstance *local, int broker);
void darwin_instance_shared_reaped(KernelLocalInstance *local, int32_t host, int status);
void darwin_instance_shared_exited(KernelLocalInstance *local, int32_t host, int status);

#endif
