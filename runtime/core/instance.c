// What every instance does, whoever holds it (instance.h).

#include "instance.h"

int32_t kernel_instance_process_gone(Instance *instance, int64_t host, int32_t status, uint64_t user_ns,
                                     uint64_t system_ns) {
    // The process table first; what else the process held in the instance after it.
    return instance->processes ? kernel_ptable_host_exited(instance->processes, host, status, user_ns, system_ns) : 0;
}
