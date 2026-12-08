#ifndef ELF_RUNTIME_LOCAL_NAMESPACE_H
#define ELF_RUNTIME_LOCAL_NAMESPACE_H

#include "rootfs.h"
#include <stdint.h>

typedef struct LocalName LocalName;
struct LocalNamespace {
    char directory[64];
    LocalName *names;
    uint64_t next_id;
};

// The names of the guest's Unix sockets in an instance. A socket the guest binds to a path is bound
// on the host in a private directory, and known here by the guest path of its parent directory as
// the mount resolves it, and its name (rootfs_socket_key); an abstract name is known by "@name".
// A path names the socket through a directory `node` of a launcher mount and a path below it, as
// the worker's mount table resolved it. Every function returns 0 or a host errno.

// Its private directory is below `base` (NULL: /tmp), whose path must be short: a socket's whole
// host path fits in sockaddr_un (ENAMETOOLONG otherwise).
int local_namespace_init(LocalNamespace *local, const char *base);
void local_namespace_destroy(LocalNamespace *local);
int local_namespace_expose(LocalNamespace *local, const char *guest_path, const char *host_path);
int local_namespace_inode(LocalNamespace *local, enum RootfsQuery query, const char *path, const char *key, int fd);
// ROOTFS_SOCKET_BIND and ROOTFS_SOCKET_CONNECT of `socket`, ROOTFS_SOCKET_UNLINK, and
// ROOTFS_SOCKET_NAME, which takes the host path in `path` and answers the guest's in the reply.
int local_namespace_query(LocalNamespace *local, const Rootfs *root, enum RootfsQuery query, RootfsNode node,
                          const char *path, int socket, RootfsReply *response);
int local_namespace_stat(LocalNamespace *local, const Rootfs *root, RootfsNode node, const char *path,
                         KernelStat *status);
int local_namespace_chmod(LocalNamespace *local, const Rootfs *root, RootfsNode node, const char *path,
                          mode_t mode);

#endif
