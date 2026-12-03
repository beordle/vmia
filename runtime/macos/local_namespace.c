#include "local_namespace.h"
#include "../host/posix/host_file.h"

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

int local_namespace_init(LocalNamespace *local) {
    *local = (LocalNamespace){.directory = "/tmp/elfrun-sockets.XXXXXX"};
    return mkdtemp(local->directory) ? 0 : -1;
}

void local_namespace_destroy(LocalNamespace *local) {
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

static int bind_name(LocalNamespace *local, const Rootfs *root, RootfsNode node, const char *path, int fd,
                     const char *key) {
    int error = 0;
    if (key[0] != '@') {
        error = rootfs_exists(root, node, path);
        if (!error) return EADDRINUSE;
        if (error != ENOENT) return error;
        error = 0;
    }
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

int local_namespace_query(LocalNamespace *local, const Rootfs *root, enum RootfsQuery query, RootfsNode node,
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
        error = rootfs_socket_key(root, node, path, key);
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
        return *entry ? EADDRINUSE : bind_name(local, root, node, path, fd, key);
    }
    if (!*entry) {
        if (key[0] == '@') return query == ROOTFS_SOCKET_UNLINK ? ENOENT : ECONNREFUSED;
        error = rootfs_exists(root, node, path);
        return error ? error : query == ROOTFS_SOCKET_UNLINK ? EROFS : ECONNREFUSED;
    }
    LocalName *name = *entry;
    if (query == ROOTFS_SOCKET_CONNECT)
        return connect(fd, (struct sockaddr *)&name->host, name->host.sun_len) ? errno : 0;
    if (query != ROOTFS_SOCKET_UNLINK) return EINVAL;
    if (name->external) return EPERM;
    if (unlink(name->host.sun_path)) return errno;
    *entry = name->next;
    free(name);
    return 0;
}

int local_namespace_stat(LocalNamespace *local, const Rootfs *root, RootfsNode node, const char *path,
                         KernelStat *status) {
    char key[ROOTFS_PATH_MAX];
    int error = rootfs_socket_key(root, node, path, key);
    if (error) return error == EINVAL ? ENOENT : error;
    LocalName *name = *find_name(local, key);
    if (!name) return ENOENT;
    struct stat host;
    if (lstat(name->host.sun_path, &host)) return errno;
    host_stat_to_kernel(&host, status);
    return 0;
}

int local_namespace_chmod(LocalNamespace *local, const Rootfs *root, RootfsNode node, const char *path,
                          mode_t mode) {
    char key[ROOTFS_PATH_MAX];
    int error = rootfs_socket_key(root, node, path, key);
    if (error) return error;
    LocalName *name = *find_name(local, key);
    if (!name) return ENOENT;
    return chmod(name->host.sun_path, mode & 0777) ? errno : 0;
}
