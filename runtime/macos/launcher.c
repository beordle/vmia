#include "instance.h"
#include "process.h"
#include "rootfs.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed(const char *operation, int error) {
    fprintf(stderr, "elfrun: %s: %s\n", operation, strerror(error));
    return 125;
}

static int worker_path(char worker[PATH_MAX]) {
    char executable[PATH_MAX], resolved[PATH_MAX];
    uint32_t capacity = sizeof(executable);
    if (_NSGetExecutablePath(executable, &capacity)) return ENAMETOOLONG;
    if (!realpath(executable, resolved)) return errno;
    *strrchr(resolved, '/') = '\0';
    int length = snprintf(worker, PATH_MAX, "%s/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker", resolved);
    return length < 0 || length >= PATH_MAX ? ENAMETOOLONG : 0;
}

static int run_standalone(const char *worker, const char *rootfs, char *argv[], unsigned options) {
    int streams[3] = {-1, -1, -1};
    for (int fd = 0; fd < 3; ++fd) {
        if (fcntl(fd, F_GETFD) >= 0) streams[fd] = fd;
        else if (errno != EBADF) return failed("check standard descriptor", errno);
    }
    Rootfs root;
    if (rootfs && rootfs_init(&root, rootfs, NULL, 0)) return failed("open rootfs", errno);
    int mount = -1;
    int input = rootfs ? rootfs_open(&root, argv[1], &mount) : open(argv[1], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (input < 0) return failed("open ELF", errno);
    int channel[2] = {-1, -1};
    if (rootfs && socketpair(AF_UNIX, SOCK_DGRAM, 0, channel)) return failed("open rootfs channel", errno);
    argv[0] = (char *)worker;
    pid_t child;
    int pack = options & WORKER_AOT_EXPORT ? -1 : worker_open_aot_pack();
    int error = worker_spawn(&child, worker, argv, input, mount, channel[1], -1, pack, streams, options);
    if (pack >= 0) close(pack);
    close(input);
    if (channel[1] >= 0) close(channel[1]);
    if (error) return failed("launch sandboxed worker", error);
    int status;
    for (;;) {
        pid_t finished = waitpid(child, &status, rootfs ? WNOHANG : 0);
        if (finished == child) break;
        if (finished < 0) {
            if (errno == EINTR) continue;
            return failed("wait for sandboxed worker", errno);
        }
        struct pollfd ready = {.fd = channel[0], .events = POLLIN};
        if (poll(&ready, 1, 20) > 0 && (ready.revents & POLLIN)) rootfs_serve(&root, channel[0], NULL, NULL);
    }
    if (rootfs) rootfs_destroy(&root);
    return worker_exit_status(status);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "instance-stop")) return instance_stop(argv[2]);
    if (argc >= 5 && !strcmp(argv[1], "run") && !strcmp(argv[2], "--instance"))
        return instance_run(argv[3], argv + 4);
    char worker[PATH_MAX];
    int error = worker_path(worker);
    if (error) return failed("resolve worker path", error);
    if (argc == 5 && !strcmp(argv[1], "instance") && !strcmp(argv[2], "--rootfs"))
        return instance_serve(worker, argv[3], NULL, argv[4]);
    if (argc == 7 && !strcmp(argv[1], "instance") && !strcmp(argv[2], "--rootfs") && !strcmp(argv[4], "--home"))
        return instance_serve(worker, argv[3], argv[5], argv[6]);
    int offline = argc >= 2 && !strcmp(argv[1], "aot-pack");
    if (argc >= 3 && (offline || !strcmp(argv[1], "run"))) {
        unsigned options = worker_options() | (offline ? WORKER_AOT_EXPORT | WORKER_FIXED_AOT : 0);
        if (argc >= 5 && !strcmp(argv[2], "--rootfs") && (!offline || argc == 5))
            return run_standalone(worker, argv[3], argv + 3, options);
        if (strcmp(argv[2], "--rootfs") && strcmp(argv[2], "--instance") && (!offline || argc == 3))
            return run_standalone(worker, NULL, argv + 1, options);
    }
    fputs("usage: elfrun run [--rootfs DIRECTORY | --instance CONTROL] ELF [ARG...]\n"
          "       elfrun aot-pack [--rootfs DIRECTORY] ELF > PACKAGE\n"
          "       elfrun instance --rootfs DIRECTORY [--home DIRECTORY] CONTROL\n"
          "       elfrun instance-stop CONTROL\n", stderr);
    return 2;
}
