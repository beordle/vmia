#include "checkpoint_channel.h"
#include "instance.h"
#include "process.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mach-o/dyld.h>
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

// The worker the instance's processes run in: the x86-64 one next to the launcher (elfrun-worker,
// which build_rosetta_macos.sh puts there), else the AArch64 one in its sandboxed app bundle.
static int worker_path(char worker[PATH_MAX]) {
    char executable[PATH_MAX], resolved[PATH_MAX];
    uint32_t capacity = sizeof(executable);
    if (_NSGetExecutablePath(executable, &capacity)) return ENAMETOOLONG;
    if (!realpath(executable, resolved)) return errno;
    *strrchr(resolved, '/') = '\0';
    int length = snprintf(worker, PATH_MAX, "%s/elfrun-worker", resolved);
    if (length < 0 || length >= PATH_MAX) return ENAMETOOLONG;
    if (!access(worker, X_OK)) return 0;
    length = snprintf(worker, PATH_MAX, "%s/ELFRuntimeWorker.app/Contents/MacOS/ELFRuntimeWorker", resolved);
    return length < 0 || length >= PATH_MAX ? ENAMETOOLONG : 0;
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

static int checkpoint_program(const char *control, const char *path, char *argv[], int saving) {
    char temporary[PATH_MAX];
    int fd;
    if (saving) {
        int size = snprintf(temporary, sizeof(temporary), "%s.partial.XXXXXX", path);
        if (size < 0 || size >= (int)sizeof(temporary)) return failed("checkpoint path", ENAMETOOLONG);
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
    int result = instance_run_checkpoint(control, argv + 1, image, save);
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
    char worker[PATH_MAX];
    int error = worker_path(worker);
    if (error) return failed("resolve worker path", error);
    if ((argc == 4 || (argc == 6 && !strcmp(argv[4], "--instance"))) &&
        !strcmp(argv[1], "boot-darwin") && !strcmp(argv[2], "--rootfs"))
        return instance_boot_darwin(worker, argv[3], argc == 6 ? argv[5] : NULL);
    if (argc >= 5 && !strcmp(argv[1], "instance") && !strcmp(argv[2], "--rootfs")) {
        DarwinSerialConfig serial = {0};
        RootfsConfig rootfs = {.root = argv[3]};
        int index = 4;
        for (; index < argc - 1; ) {
            if (!strcmp(argv[index], "--home") && !rootfs.home && index + 1 < argc - 1) {
                rootfs.home = argv[index + 1];
                index += 2;
            } else if (!strcmp(argv[index], "--serial") && index + 2 < argc - 1) {
                int error = darwin_serial_authorize(&serial, argv[index + 1], argv[index + 2]);
                if (error) return failed("authorize instance serial port", error);
                index += 3;
            } else if (!strcmp(argv[index], "--darwin-external-root") && !rootfs.external_darwin_root) {
                rootfs.external_darwin_root = 1;
                ++index;
            } else break;
        }
        if (index == argc - 1) return instance_serve(worker, &rootfs, argv[index], &serial);
    }
    // Every program runs in an instance: --instance names one, and --rootfs or --rootfs-rw makes
    // one of the run's own, which ends with it.
    int run = argc >= 2 && !strcmp(argv[1], "run");
    int checkpoint = argc >= 2 && !strcmp(argv[1], "checkpoint");
    int restore = argc >= 2 && !strcmp(argv[1], "restore");
    if (run || checkpoint || restore) {
        RootfsConfig rootfs = {0};
        int index = 2;
        if (run && index + 2 < argc && (!strcmp(argv[index], "--bind-ro") || !strcmp(argv[index], "--bind-rw"))) {
            rootfs.volume = argv[index + 1];
            rootfs.volume_guest = argv[index + 2];
            rootfs.volume_writable = !strcmp(argv[index], "--bind-rw");
            index += 3;
        }
        const char *control = NULL;
        if (index + 1 < argc && !strcmp(argv[index], "--instance") && !rootfs.volume) control = argv[index + 1];
        else if (index + 1 < argc && (!strcmp(argv[index], "--rootfs") || !strcmp(argv[index], "--rootfs-rw"))) {
            rootfs.root = argv[index + 1];
            rootfs.writable_root = !strcmp(argv[index], "--rootfs-rw");
        } else goto usage;
        index += 2;
        // run: PROGRAM [ARG...]; checkpoint: SNAPSHOT -- PROGRAM [ARG...]; restore: SNAPSHOT
        if (run ? index >= argc : checkpoint ? index + 2 >= argc || strcmp(argv[index + 1], "--") : index + 1 != argc)
            goto usage;
        PrivateInstance own = {.supervisor = -1};
        if (!control) {
            if ((error = instance_private_start(&own, worker, &rootfs))) return failed("start the run's instance", error);
            control = own.control;
        }
        char *restore_argv[] = {worker, "--restore", NULL};
        int status = run ? instance_run(control, argv + index)
                   : checkpoint_program(control, argv[index], checkpoint ? argv + index + 1 : restore_argv, checkpoint);
        instance_private_stop(&own);
        return status;
    }
usage:
    fputs("usage: elfrun run [--bind-ro HOST GUEST | --bind-rw HOST GUEST] {--rootfs DIRECTORY | --rootfs-rw DIRECTORY}\n"
          "                  PROGRAM [ARG...]\n"
          "       elfrun run --instance CONTROL PROGRAM [ARG...]\n"
          "       elfrun boot-darwin --rootfs DIRECTORY [--instance CONTROL]\n"
          "       elfrun instance --rootfs DIRECTORY [--home DIRECTORY] [--serial HOST GUEST]... [--darwin-external-root] CONTROL\n"
          "       elfrun serial-list\n"
          "       elfrun checkpoint {--rootfs DIRECTORY | --rootfs-rw DIRECTORY | --instance CONTROL} SNAPSHOT\n"
          "                         -- PROGRAM [ARG...]\n"
          "       elfrun restore {--rootfs DIRECTORY | --rootfs-rw DIRECTORY | --instance CONTROL} SNAPSHOT\n"
          "       elfrun instance-camera CONTROL {attach|detach}\n"
          "       elfrun instance-stop CONTROL\n", stderr);
    return 2;
}
