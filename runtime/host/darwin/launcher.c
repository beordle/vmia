#include "checkpoint_channel.h"
#include "instance.h"
#include "process.h"
#include "rootfs.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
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

static volatile sig_atomic_t checkpoint_requested;

static void request_checkpoint(int signal) {
    (void)signal;
    checkpoint_requested = 1;
}

static int run_standalone(const char *worker, const char *rootfs, char *argv[], unsigned options,
                          int checkpoint, const WorkerCheckpointPublisher *publisher) {
    int streams[3] = {-1, -1, -1};
    for (int fd = 0; fd < 3; ++fd) {
        if (fcntl(fd, F_GETFD) >= 0) streams[fd] = fd;
        else if (errno != EBADF) return failed("check standard descriptor", errno);
    }
    Rootfs root;
    if (rootfs && rootfs_init(&root, rootfs, NULL, 0, NULL)) return failed("open rootfs", errno);
    // With a root directory the worker opens the program itself, through it; without one, the
    // program is a host file the worker is handed open.
    int input = rootfs ? -1 : open(argv[1], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (!rootfs && input < 0) return failed("open ELF", errno);
    int channel[2] = {-1, -1};
    if (rootfs && socketpair(AF_UNIX, SOCK_DGRAM, 0, channel)) return failed("open rootfs channel", errno);
    int control[2] = {-1, -1};
    if (publisher && socketpair(AF_UNIX, SOCK_STREAM, 0, control)) return failed("open checkpoint channel", errno);
    argv[0] = (char *)worker;
    pid_t child;
    int error = worker_spawn(&child, worker, argv, input, channel[1], -1, checkpoint, control[1], streams, options);
    if (input >= 0) close(input);
    if (channel[1] >= 0) close(channel[1]);
    if (control[1] >= 0) close(control[1]);
    if (error) return failed("launch sandboxed worker", error);
    int status;
    for (;;) {
        pid_t finished = waitpid(child, &status, rootfs ? WNOHANG : 0);
        if (finished == child) break;
        if (finished < 0) {
            if (errno == EINTR) continue;
            return failed("wait for sandboxed worker", errno);
        }
        struct pollfd ready[] = {{channel[0], POLLIN, 0}, {control[0], POLLIN, 0}};
        if (poll(ready, 2, 20) > 0) {
            if (ready[0].revents & POLLIN) rootfs_serve(&root, channel[0], NULL, NULL);
            if (ready[1].revents && (!(ready[1].revents & POLLIN) || worker_checkpoint_answer(control[0], publisher))) {
                close(control[0]);
                control[0] = -1;
            }
        }
        if (control[0] >= 0 && checkpoint_requested) {
            checkpoint_requested = 0;
            const char request = CHECKPOINT_SAVE;
            (void)send(control[0], &request, 1, MSG_NOSIGNAL);
        }
    }
    if (control[0] >= 0) close(control[0]);
    if (channel[0] >= 0) close(channel[0]);
    if (rootfs) rootfs_destroy(&root);
    return worker_exit_status(status);
}

typedef struct {
    const char *temporary, *destination;
    int published;
} CheckpointDestination;

static int publish_checkpoint(void *opaque) {
    CheckpointDestination *destination = opaque;
    if (link(destination->temporary, destination->destination)) return failed("publish checkpoint", errno);
    destination->published = 1;
    return 0;
}

typedef struct {
    int socket, file;
} CheckpointStream;

static int store_checkpoint_chunk(int fd, const unsigned char *bytes, size_t size) {
    while (size) {
        ssize_t count = write(fd, bytes, size);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count < 0 ? errno : EIO;
        bytes += count;
        size -= (size_t)count;
    }
    return 0;
}

static void *receive_checkpoint(void *opaque) {
    const CheckpointStream *stream = opaque;
    unsigned char buffer[65536];
    uint32_t length;
    while (!checkpoint_channel_read(stream->socket, &length, sizeof(length))) {
        int error = ftruncate(stream->file, 0) || lseek(stream->file, 0, SEEK_SET) < 0 ? errno : 0;
        while (length && length != CHECKPOINT_STREAM_CANCEL) {
            while (length) {
                size_t count = length < sizeof(buffer) ? length : sizeof(buffer);
                if (checkpoint_channel_read(stream->socket, buffer, count)) return NULL;
                if (!error) error = store_checkpoint_chunk(stream->file, buffer, count);
                length -= (uint32_t)count;
            }
            if (checkpoint_channel_read(stream->socket, &length, sizeof(length))) return NULL;
        }
        if (length == CHECKPOINT_STREAM_CANCEL) continue;
        char magic[8];
        if (!error && (pread(stream->file, magic, sizeof(magic), 0) != sizeof(magic) ||
                       memcmp(magic, "VMIASNAP", sizeof(magic)))) error = EINVAL;
        if (!error && fsync(stream->file)) error = errno;
        const uint32_t result = (uint32_t)error;
        if (checkpoint_channel_send(stream->socket, &result, sizeof(result))) break;
    }
    return NULL;
}

static int checkpoint_program(const char *worker, const char *rootfs, const char *control,
                              const char *path, char *argv[], int saving) {
    char temporary[PATH_MAX];
    int fd;
    if (saving) {
        int size = snprintf(temporary, sizeof(temporary), "%s.partial.XXXXXX", path);
        if (size < 0 || size >= (int)sizeof(temporary)) return failed("checkpoint path", ENAMETOOLONG);
        struct sigaction action = {.sa_handler = request_checkpoint};
        sigemptyset(&action.sa_mask);
        if (!control && sigaction(SIGUSR2, &action, NULL)) return failed("install checkpoint signal", errno);
        fd = mkstemp(temporary);
    } else fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return failed("open checkpoint", errno);
    CheckpointDestination destination = {.temporary = temporary, .destination = path};
    WorkerCheckpointPublisher publisher = {.publish = publish_checkpoint, .context = &destination};
    const WorkerCheckpointPublisher *save = saving ? &publisher : NULL;
    int sockets[2] = {-1, -1};
    CheckpointStream stream;
    pthread_t writer;
    int image = fd;
    if (saving) {
        // Only the host writes the published document. A sandboxed worker can
        // stream bytes, but it never receives a descriptor to the user's file.
        int error = socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) ? errno : 0;
        if (!error) {
            stream = (CheckpointStream){.socket = sockets[0], .file = fd};
            error = pthread_create(&writer, NULL, receive_checkpoint, &stream);
        }
        if (error) {
            if (sockets[0] >= 0) close(sockets[0]);
            if (sockets[1] >= 0) close(sockets[1]);
            close(fd);
            unlink(temporary);
            return failed("prepare checkpoint stream", error);
        }
        image = sockets[1];
    }
    int result = control ? instance_run_checkpoint(control, argv + 1, image, save) :
                           run_standalone(worker, rootfs, argv, worker_options(), image, save);
    if (saving) {
        shutdown(sockets[0], SHUT_RDWR);
        pthread_join(writer, NULL);
        close(sockets[0]);
        close(sockets[1]);
        if (!result && !destination.published) result = failed("guest exited before saving a checkpoint", EINVAL);
    }
    close(fd);
    if (saving) unlink(temporary);
    return result;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "serial-list")) {
        int error = darwin_serial_list();
        return error ? failed("list host serial ports", error) : 0;
    }
    if (argc == 3 && !strcmp(argv[1], "instance-stop")) return instance_stop(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "instance-restored")) return instance_restored(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "instance-capture-rejected")) return instance_capture_rejected(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "instance-camera") &&
        (!strcmp(argv[3], "attach") || !strcmp(argv[3], "detach")))
        return instance_camera(argv[2], !strcmp(argv[3], "attach"));
    if (argc >= 5 && !strcmp(argv[1], "run") && !strcmp(argv[2], "--instance"))
        return instance_run(argv[3], argv + 4);
    char worker[PATH_MAX];
    int error = worker_path(worker);
    if (error) return failed("resolve worker path", error);
    if ((argc == 4 || (argc == 6 && !strcmp(argv[4], "--instance"))) &&
        !strcmp(argv[1], "boot-darwin") && !strcmp(argv[2], "--rootfs"))
        return instance_boot_darwin(worker, argv[3], argc == 6 ? argv[5] : NULL);
    if (argc >= 5 && (!strcmp(argv[2], "--rootfs") || !strcmp(argv[2], "--instance"))) {
        const char *control = !strcmp(argv[2], "--instance") ? argv[3] : NULL;
        const char *root = control ? NULL : argv[3];
        if (argc >= 7 && !strcmp(argv[1], "checkpoint") && !strcmp(argv[5], "--"))
            return checkpoint_program(worker, root, control, argv[4], argv + 5, 1);
        if (argc == 5 && !strcmp(argv[1], "restore")) {
            char *restore[] = {worker, "--restore", NULL};
            return checkpoint_program(worker, root, control, argv[4], restore, 0);
        }
    }
    if (argc >= 5 && !strcmp(argv[1], "instance") && !strcmp(argv[2], "--rootfs")) {
        DarwinSerialConfig serial = {0};
        const char *home = NULL;
        int external_darwin_root = 0;
        int index = 4;
        for (; index < argc - 1; ) {
            if (!strcmp(argv[index], "--home") && !home && index + 1 < argc - 1) {
                home = argv[index + 1];
                index += 2;
            } else if (!strcmp(argv[index], "--serial") && index + 2 < argc - 1) {
                int error = darwin_serial_authorize(&serial, argv[index + 1], argv[index + 2]);
                if (error) return failed("authorize instance serial port", error);
                index += 3;
            } else if (!strcmp(argv[index], "--darwin-external-root") && !external_darwin_root) {
                external_darwin_root = 1;
                ++index;
            } else break;
        }
        if (index == argc - 1) return instance_serve(worker, argv[3], home, argv[index], &serial, external_darwin_root);
    }
    if (argc >= 3 && !strcmp(argv[1], "run")) {
        unsigned options = worker_options();
        if (argc >= 5 && !strcmp(argv[2], "--rootfs"))
            return run_standalone(worker, argv[3], argv + 3, options, -1, NULL);
        if (strcmp(argv[2], "--rootfs") && strcmp(argv[2], "--instance"))
            return run_standalone(worker, NULL, argv + 1, options, -1, NULL);
    }
    fputs("usage: elfrun run [--rootfs DIRECTORY | --instance CONTROL] ELF [ARG...]\n"
          "       elfrun boot-darwin --rootfs DIRECTORY [--instance CONTROL]\n"
          "       elfrun instance --rootfs DIRECTORY [--home DIRECTORY] [--serial HOST GUEST]... [--darwin-external-root] CONTROL\n"
          "       elfrun serial-list\n"
          "       elfrun checkpoint --rootfs DIRECTORY SNAPSHOT -- ELF [ARG...]\n"
          "       elfrun restore --rootfs DIRECTORY SNAPSHOT\n"
          "       elfrun checkpoint --instance CONTROL SNAPSHOT -- ELF [ARG...]\n"
          "       elfrun restore --instance CONTROL SNAPSHOT\n"
          "       elfrun instance-camera CONTROL {attach|detach}\n"
          "       elfrun instance-stop CONTROL\n", stderr);
    return 2;
}
