#include "local_namespace.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

struct LocalName {
    LocalName *next;
    struct sockaddr_un host;
    int external;
    char guest[];
};

enum { DESKTOP_CAPTURE, DESKTOP_SAVED, DESKTOP_RESTORE };
enum { DESKTOP_CHECKPOINT_LIMIT = 32, DESKTOP_CONNECTION_LIMIT = 16 };

struct LocalCheckpoint {
    LocalCheckpoint *next;
    dev_t device;
    ino_t inode;
    int image, phase;
    unsigned count;
    struct { uint64_t id; int fd; } connection[DESKTOP_CONNECTION_LIMIT];
};

static void close_checkpoint(LocalCheckpoint *checkpoint) {
    for (unsigned i = 0; i < checkpoint->count; ++i) close(checkpoint->connection[i].fd);
    close(checkpoint->image);
    free(checkpoint);
}

int local_namespace_init(LocalNamespace *local) {
    *local = (LocalNamespace){.directory = "/tmp/elfrun-sockets.XXXXXX"};
    return mkdtemp(local->directory) ? 0 : -1;
}

void local_namespace_destroy(LocalNamespace *local) {
    while (local->checkpoints) {
        LocalCheckpoint *next = local->checkpoints->next;
        close_checkpoint(local->checkpoints);
        local->checkpoints = next;
    }
    for (LocalName *name = local->names; name;) {
        LocalName *next = name->next;
        if (!name->external) unlink(name->host.sun_path);
        free(name);
        name = next;
    }
    rmdir(local->directory);
}

int local_namespace_expose(LocalNamespace *local, const char *guest_path, const char *host_path) {
    if (!guest_path || !*guest_path || !host_path || !*host_path) return EINVAL;
    size_t hlen = strlen(host_path);
    if (hlen >= sizeof(((struct sockaddr_un *)0)->sun_path)) return ENAMETOOLONG;
    size_t glen = strlen(guest_path) + 1;
    LocalName *name = calloc(1, sizeof(*name) + glen);
    if (!name) return ENOMEM;
    name->external = 1;
    name->host.sun_family = AF_UNIX;
    memcpy(name->host.sun_path, host_path, hlen + 1);
    name->host.sun_len = (unsigned char)(offsetof(struct sockaddr_un, sun_path) + hlen + 1);
    memcpy(name->guest, guest_path, glen);
    name->next = local->names;
    local->names = name;
    return 0;
}

static LocalName **find_name(LocalNamespace *local, const char *guest) {
    LocalName **entry = &local->names;
    while (*entry && strcmp((*entry)->guest, guest)) entry = &(*entry)->next;
    return entry;
}

static int local_socket(int fd) {
    int mode = fcntl(fd, F_GETFL);
    struct sockaddr_storage address;
    socklen_t size = sizeof(address);
    int type;
    socklen_t type_size = sizeof(type);
    return mode >= 0 && (mode & O_NONBLOCK) &&
           !getsockname(fd, (struct sockaddr *)&address, &size) && address.ss_family == AF_UNIX &&
           !getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_size) && (type == SOCK_STREAM || type == SOCK_DGRAM);
}

static LocalCheckpoint **find_checkpoint(LocalNamespace *local, const struct stat *image) {
    LocalCheckpoint **entry = &local->checkpoints;
    while (*entry && ((*entry)->device != image->st_dev || (*entry)->inode != image->st_ino))
        entry = &(*entry)->next;
    return entry;
}

static int checkpoint_image(int fd, struct stat *image) {
    if (fstat(fd, image)) return errno;
    return S_ISREG(image->st_mode) ? 0 : EINVAL;
}

void local_checkpoint_collect(LocalNamespace *local) {
    LocalCheckpoint **entry = &local->checkpoints;
    while (*entry) {
        LocalCheckpoint *checkpoint = *entry;
        struct stat image;
        // An unlinked snapshot has been discarded. An active restore may
        // continue using its already opened image even after deletion.
        if (checkpoint->phase == DESKTOP_SAVED && !fstat(checkpoint->image, &image) && !image.st_nlink) {
            *entry = checkpoint->next;
            close_checkpoint(checkpoint);
        } else entry = &checkpoint->next;
    }
}

int local_checkpoint_begin(LocalNamespace *local, int snapshot, int restoring) {
    struct stat image;
    int error = checkpoint_image(snapshot, &image);
    if (error) return error;
    if (!restoring) local_checkpoint_collect(local);
    LocalCheckpoint **entry = find_checkpoint(local, &image);
    if (restoring) {
        // A CPU-only snapshot has no connection to import.
        if (!*entry) return 0;
        if ((*entry)->phase != DESKTOP_SAVED) return EBUSY;
        (*entry)->phase = DESKTOP_RESTORE;
        return 0;
    }
    if (*entry) return EBUSY;
    unsigned count = 0;
    for (LocalCheckpoint *item = local->checkpoints; item; item = item->next) ++count;
    if (count >= DESKTOP_CHECKPOINT_LIMIT) return ENOSPC;
    LocalCheckpoint *checkpoint = calloc(1, sizeof(*checkpoint));
    if (!checkpoint) return ENOMEM;
    checkpoint->image = fcntl(snapshot, F_DUPFD_CLOEXEC, 0);
    if (checkpoint->image < 0) { error = errno; free(checkpoint); return error; }
    checkpoint->device = image.st_dev;
    checkpoint->inode = image.st_ino;
    checkpoint->phase = DESKTOP_CAPTURE;
    *entry = checkpoint;
    return 0;
}

void local_checkpoint_finish(LocalNamespace *local, int snapshot, int restoring, int committed) {
    struct stat image;
    if (checkpoint_image(snapshot, &image)) return;
    LocalCheckpoint **entry = find_checkpoint(local, &image);
    LocalCheckpoint *checkpoint = *entry;
    if (!checkpoint || checkpoint->phase != (restoring ? DESKTOP_RESTORE : DESKTOP_CAPTURE)) return;
    if (checkpoint->count && committed != restoring) {
        // A successful save and a failed restore both leave a reusable image.
        checkpoint->phase = DESKTOP_SAVED;
    } else {
        *entry = checkpoint->next;
        close_checkpoint(checkpoint);
    }
}

static int desktop_checkpoint_stream(const LocalNamespace *local, int fd) {
    struct sockaddr_un peer = {0};
    socklen_t length = sizeof(peer);
    int type;
    socklen_t size = sizeof(type);
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) || type != SOCK_STREAM || !local_socket(fd)) return 0;
    if (getpeername(fd, (struct sockaddr *)&peer, &length)) {
        struct stat status;
        char byte;
        if (recv(fd, &byte, sizeof(byte), MSG_PEEK | MSG_DONTWAIT) != 0 || fstat(fd, &status)) return 0;
        // The peer name disappears when VirGL closes. Accept only sockets
        // previously connected through this broker and now at EOF.
        for (unsigned i = 0; i < sizeof(local->gpu_connections) / sizeof(local->gpu_connections[0]); ++i) {
            if (status.st_ino && local->gpu_connections[i].inode == status.st_ino &&
                local->gpu_connections[i].device == status.st_dev) return 1;
        }
        return 0;
    }
    if (peer.sun_family != AF_UNIX ||
        length <= offsetof(struct sockaddr_un, sun_path) || !memchr(peer.sun_path, 0, sizeof(peer.sun_path))) return 0;
    for (const LocalName *name = local->names; name; name = name->next) {
        if (!name->external || strcmp(name->host.sun_path, peer.sun_path)) continue;
        if (!strcmp(name->guest, "/tmp/wayland-0") || !strcmp(name->guest, "/run/user/0/wayland-0") ||
            !strcmp(name->guest, "/run/user/1000/wayland-0")) return 1;
    }
    return 0;
}

int local_checkpoint_hold_stream(LocalNamespace *local, int snapshot, uint64_t id, int fd) {
    struct stat image;
    int error = checkpoint_image(snapshot, &image);
    if (error) return error;
    LocalCheckpoint *checkpoint = *find_checkpoint(local, &image);
    if (!id || !checkpoint || checkpoint->phase != DESKTOP_CAPTURE) return ESTALE;
    if (!desktop_checkpoint_stream(local, fd)) return ENOTSUP;
    for (unsigned i = 0; i < checkpoint->count; ++i) {
        if (checkpoint->connection[i].id != id) continue;
        struct stat stored, offered;
        if (fstat(checkpoint->connection[i].fd, &stored) || fstat(fd, &offered)) return errno;
        return stored.st_dev == offered.st_dev && stored.st_ino == offered.st_ino ? 0 : EEXIST;
    }
    if (checkpoint->count >= DESKTOP_CONNECTION_LIMIT) return ENOSPC;
    int retained = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (retained < 0) return errno;
    unsigned i = checkpoint->count++;
    checkpoint->connection[i].id = id;
    checkpoint->connection[i].fd = retained;
    return 0;
}

int local_checkpoint_import_stream(LocalNamespace *local, int snapshot, uint64_t id, int *fd) {
    struct stat image;
    int error = checkpoint_image(snapshot, &image);
    if (error) return error;
    LocalCheckpoint *checkpoint = *find_checkpoint(local, &image);
    if (!id || !checkpoint || checkpoint->phase != DESKTOP_RESTORE) return ESTALE;
    for (unsigned i = 0; i < checkpoint->count; ++i) {
        if (checkpoint->connection[i].id != id) continue;
        *fd = fcntl(checkpoint->connection[i].fd, F_DUPFD_CLOEXEC, 0);
        return *fd < 0 ? errno : 0;
    }
    return ESTALE;
}

static int bind_name(LocalNamespace *local, const Rootfs *root, int fd, const char *key) {
    if (key[0] != '@') {
        struct stat info;
        int error = rootfs_lstat(root, key, &info);
        if (!error) return EADDRINUSE;
        if (error != ENOENT) return error;
    }
    int error = 0;
    size_t length = strlen(key) + 1;
    LocalName *name = calloc(1, sizeof(*name) + length);
    if (!name) return ENOMEM;
    name->host.sun_family = AF_UNIX;
    int size = snprintf(name->host.sun_path, sizeof(name->host.sun_path),
                        "%s/%llx", local->directory, (unsigned long long)++local->next_id);
    if (size < 0 || (size_t)size >= sizeof(name->host.sun_path)) error = ENAMETOOLONG;
    else {
        name->host.sun_len = (unsigned char)(offsetof(struct sockaddr_un, sun_path) + size + 1);
        error = bind(fd, (struct sockaddr *)&name->host, name->host.sun_len) ? errno : 0;
    }
    if (error) {
        free(name);
        return error;
    }
    memcpy(name->guest, key, length);
    name->next = local->names;
    local->names = name;
    return 0;
}

int local_namespace_query(LocalNamespace *local, const Rootfs *root, enum RootfsQuery query,
                          const char *path, int fd, RootfsReply *response) {
    if (query == ROOTFS_SOCKET_NAME) {
        for (const LocalName *name = local->names; name; name = name->next)
            if (!strcmp(name->host.sun_path, path)) {
                strcpy(response->path, name->guest);
                return 0;
            }
        return ENOENT;
    }
    if ((query == ROOTFS_SOCKET_BIND || query == ROOTFS_SOCKET_CONNECT) && !local_socket(fd)) return EINVAL;
    char key[ROOTFS_PATH_MAX];
    int error = 0;
    if (path[0] == '@') {
        size_t plen = strlen(path);
        if (plen >= sizeof(key)) return ENAMETOOLONG;
        memcpy(key, path, plen + 1);
    } else {
        error = rootfs_socket_key(root, path, key);
    }
    if (error) return error;
    LocalName **entry = find_name(local, key);
    if (query == ROOTFS_SOCKET_BIND) {
        if (*entry && key[0] == '@' && !(*entry)->external) {
            int probe = socket(AF_UNIX, SOCK_STREAM, 0);
            int stale = 0;
            if (probe >= 0) {
                fcntl(probe, F_SETFL, O_NONBLOCK);
                if (connect(probe, (struct sockaddr *)&(*entry)->host, (*entry)->host.sun_len) < 0 &&
                    (errno == ECONNREFUSED || errno == ENOENT))
                    stale = 1;
                close(probe);
            }
            if (stale) {
                LocalName *old = *entry;
                unlink(old->host.sun_path);
                *entry = old->next;
                free(old);
            }
        }
        return *entry ? EADDRINUSE : bind_name(local, root, fd, key);
    }
    if (!*entry) {
        if (key[0] == '@') return query == ROOTFS_SOCKET_UNLINK ? ENOENT : ECONNREFUSED;
        struct stat info;
        error = rootfs_lstat(root, key, &info);
        return error ? error : query == ROOTFS_SOCKET_UNLINK ? EROFS : ECONNREFUSED;
    }
    LocalName *name = *entry;
    if (query == ROOTFS_SOCKET_CONNECT) {
        if (connect(fd, (struct sockaddr *)&name->host, name->host.sun_len)) return errno;
        if (name->external && !strcmp(name->guest, "/tmp/vmia-virgl")) {
            struct stat status;
            if (!fstat(fd, &status)) {
                unsigned index = local->next_gpu_connection++ %
                                 (sizeof(local->gpu_connections) / sizeof(local->gpu_connections[0]));
                local->gpu_connections[index].device = status.st_dev;
                local->gpu_connections[index].inode = status.st_ino;
            }
        }
        return 0;
    }
    if (query != ROOTFS_SOCKET_UNLINK) return EINVAL;
    if (name->external) return EPERM;
    if (unlink(name->host.sun_path)) return errno;
    *entry = name->next;
    free(name);
    return 0;
}

int local_namespace_stat(LocalNamespace *local, const Rootfs *root, const char *path, struct stat *status) {
    char key[ROOTFS_PATH_MAX];
    int error = rootfs_socket_key(root, path, key);
    if (error) return error == EINVAL ? ENOENT : error;
    LocalName *name = *find_name(local, key);
    if (!name) return ENOENT;
    return lstat(name->host.sun_path, status) ? errno : 0;
}

int local_namespace_chmod(LocalNamespace *local, const Rootfs *root, const char *path, mode_t mode) {
    char key[ROOTFS_PATH_MAX];
    int error = rootfs_socket_key(root, path, key);
    if (error) return error;
    LocalName *name = *find_name(local, key);
    if (!name) return ENOENT;
    return chmod(name->host.sun_path, mode & 0777) ? errno : 0;
}
