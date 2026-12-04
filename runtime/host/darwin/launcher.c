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
    // With a root directory the worker opens the program itself, through it; without one, the
    // program is a host file the worker is handed open.
    int input = rootfs ? -1 : open(argv[1], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (!rootfs && input < 0) return failed("open ELF", errno);
    int channel[2] = {-1, -1};
    if (rootfs && socketpair(AF_UNIX, SOCK_DGRAM, 0, channel)) return failed("open rootfs channel", errno);
    argv[0] = (char *)worker;
    pid_t child;
    int error = worker_spawn(&child, worker, argv, input, channel[1], -1, streams, options);
    if (input >= 0) close(input);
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
    if (argc == 2 && !strcmp(argv[1], "serial-list")) {
        int error = darwin_serial_list();
        return error ? failed("list host serial ports", error) : 0;
    }
    if (argc == 3 && !strcmp(argv[1], "instance-stop")) return instance_stop(argv[2]);
    if (argc >= 5 && !strcmp(argv[1], "run") && !strcmp(argv[2], "--instance"))
        return instance_run(argv[3], argv + 4);
    char worker[PATH_MAX];
    int error = worker_path(worker);
    if (error) return failed("resolve worker path", error);
    if (argc >= 5 && !strcmp(argv[1], "instance") && !strcmp(argv[2], "--rootfs")) {
        DarwinSerialConfig serial = {0};
        const char *home = NULL;
        int index = 4;
        for (; index < argc - 1; ) {
            if (!strcmp(argv[index], "--home") && !home && index + 1 < argc - 1) {
                home = argv[index + 1];
                index += 2;
            } else if (!strcmp(argv[index], "--serial") && index + 2 < argc - 1) {
                int error = darwin_serial_authorize(&serial, argv[index + 1], argv[index + 2]);
                if (error) return failed("authorize instance serial port", error);
                index += 3;
            } else break;
        }
        if (index == argc - 1) return instance_serve(worker, argv[3], home, argv[index], &serial);
    }
    if (argc >= 3 && !strcmp(argv[1], "run")) {
        unsigned options = worker_options();
        if (argc >= 5 && !strcmp(argv[2], "--rootfs"))
            return run_standalone(worker, argv[3], argv + 3, options);
        if (strcmp(argv[2], "--rootfs") && strcmp(argv[2], "--instance"))
            return run_standalone(worker, NULL, argv + 1, options);
    }
    fputs("usage: elfrun run [--rootfs DIRECTORY | --instance CONTROL] ELF [ARG...]\n"
          "       elfrun instance --rootfs DIRECTORY [--home DIRECTORY] [--serial HOST GUEST]... CONTROL\n"
          "       elfrun serial-list\n"
          "       elfrun instance-stop CONTROL\n", stderr);
    return 2;
}
