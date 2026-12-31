#include "spawn_limit.h"

#include <errno.h>
#include <stdatomic.h>
#include <unistd.h>

// It names all of them: the kernel does not say which one refused, and the limit of a cgroup above
// the caller's own cannot even be read from inside a container.
static const char advice[] =
    "vmia: the host refused another thread or process (EAGAIN); each guest thread is one of the host's. "
    "Raise the limit that is reached: the container's or service's (pids.max of its cgroup: docker "
    "--pids-limit, systemd TasksMax), the user's (ulimit -u), or the machine's (sysctl kernel.pid_max, "
    "kernel.threads-max, vm.max_map_count)\n";

static _Atomic int reported;

void linux_spawn_limit_report(int error) {
    if (error != EAGAIN || atomic_exchange(&reported, 1)) return;
    int saved = errno;
    (void)!write(STDERR_FILENO, advice, sizeof(advice) - 1);
    errno = saved;
}
