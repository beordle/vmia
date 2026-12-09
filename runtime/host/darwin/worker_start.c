#include "worker_start.h"
#include "process.h"

#include "host/posix/errno_map.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int read_whole(int fd, char *bytes, size_t size) {
    for (size_t done = 0; done < size;) {
        ssize_t count = pread(fd, bytes + done, size - done, (off_t)done);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count < 0 ? errno : EINVAL;
        done += (size_t)count;
    }
    return 0;
}

int worker_start_read(int fd, char **bytes, WorkerStart *start) {
    *start = (WorkerStart){0};
    *bytes = NULL;
    struct stat status;
    if (fstat(fd, &status)) return errno;
    if (!S_ISREG(status.st_mode) || status.st_size <= 0 || status.st_size > WORKER_START_BYTES) return EINVAL;
    size_t size = (size_t)status.st_size;
    char *data = malloc(size);
    if (!data) return ENOMEM;
    int error = read_whole(fd, data, size);
    if (!error) {
        int decoded = worker_start_decode(data, size, start);
        error = decoded == -LINUX_ENOMEM ? ENOMEM : decoded ? EINVAL : 0;
    }
    if (error) {
        free(data);
        return error;
    }
    *bytes = data;
    return 0;
}

void worker_start_ready(const WorkerStart *start) {
    static bool said;
    if (!start->ready || said) return;
    said = true;
    static const char ready = 1;
    while (write(WORKER_READY_FD, &ready, 1) < 0 && errno == EINTR) {}
    close(WORKER_READY_FD);
}
