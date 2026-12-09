// Mesa's platform layer (src/mesa/util/os_misc.h, os_file.h) for WASI, which upstream's
// os_misc.c and os_file.c do not know: the three of its functions virglrenderer calls.

#include "port.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include "util/os_file.h"
#include "util/os_misc.h"

void os_log_message(const char *message) {
    fputs(message, stderr);
}

const char *os_get_option(const char *name) {
    return getenv(name);
}

// A module of one thread has no descriptors to duplicate for virglrenderer: its fence and blob
// descriptors are not asked for (host/virgl/host_gpu_virgl.c).
int os_dupfd_cloexec(int fd) {
    (void)fd;
    errno = ENOSYS;
    return -1;
}
