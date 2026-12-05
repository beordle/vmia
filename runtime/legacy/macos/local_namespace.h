#ifndef ELF_RUNTIME_LOCAL_NAMESPACE_H
#define ELF_RUNTIME_LOCAL_NAMESPACE_H

#include "rootfs.h"
#include <stdint.h>

typedef struct LocalName LocalName;
typedef struct LocalCheckpoint LocalCheckpoint;
struct LocalNamespace {
    char directory[64];
    LocalName *names;
    uint64_t next_id;
    LocalCheckpoint *checkpoints;
    unsigned next_gpu_connection;
    struct { dev_t device; ino_t inode; } gpu_connections[128];
};

int local_namespace_init(LocalNamespace *local);
void local_namespace_destroy(LocalNamespace *local);
int local_namespace_expose(LocalNamespace *local, const char *guest_path, const char *host_path);
int local_namespace_query(LocalNamespace *local, const Rootfs *root, enum RootfsQuery query,
                          const char *path, int socket, RootfsReply *response);
int local_namespace_stat(LocalNamespace *local, const Rootfs *root, const char *path, struct stat *status);
int local_namespace_chmod(LocalNamespace *local, const Rootfs *root, const char *path, mode_t mode);
int local_checkpoint_begin(LocalNamespace *local, int snapshot, int restoring);
void local_checkpoint_collect(LocalNamespace *local);
void local_checkpoint_finish(LocalNamespace *local, int snapshot, int restoring, int committed);
int local_checkpoint_hold_stream(LocalNamespace *local, int snapshot, uint64_t id, int connection);
int local_checkpoint_import_stream(LocalNamespace *local, int snapshot, uint64_t id, int *connection);

#endif
