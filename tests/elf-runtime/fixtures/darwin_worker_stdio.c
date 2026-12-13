#include "host/darwin/process.h"

#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc == 2) {
        struct stat null, stream;
        if (stat("/dev/null", &null)) return 1;
        for (int fd = 0; fd < 3; ++fd) {
            if (fstat(fd, &stream) || !S_ISCHR(stream.st_mode) ||
                stream.st_rdev != null.st_rdev) return 2;
            int flags = fcntl(fd, F_GETFL);
            if (flags < 0 || (flags & O_ACCMODE) != (fd ? O_WRONLY : O_RDONLY)) return 3;
        }
        FILE *next = tmpfile();
        if (!next || fileno(next) < 3) return 4;
        fclose(next);
        return 0;
    }
    int absent[3] = {-1, -1, -1};
    pid_t child;
    if (worker_spawn(&child, argv[0], -1, -1, -1, -1, -1, -1, -1, absent)) return 5;
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) return 6;
    return WEXITSTATUS(status);
}
