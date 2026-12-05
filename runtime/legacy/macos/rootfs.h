#ifndef ELF_RUNTIME_ROOTFS_H
#define ELF_RUNTIME_ROOTFS_H

#define ROOTFS_PATH_MAX 4096

#include <sys/stat.h>
#include <stdint.h>

enum RootfsQuery {
    ROOTFS_OPEN, ROOTFS_STAT, ROOTFS_LSTAT, ROOTFS_CWD, ROOTFS_LIST, ROOTFS_DESCRIBE,
    ROOTFS_MKDIR, ROOTFS_MKFIFO, ROOTFS_UNLINK, ROOTFS_RMDIR, ROOTFS_RENAME, ROOTFS_LINK, ROOTFS_SYMLINK, ROOTFS_READLINK, ROOTFS_CHMOD, ROOTFS_CHMOD_FD, ROOTFS_TIMES,
    ROOTFS_SOCKET_BIND, ROOTFS_SOCKET_CONNECT, ROOTFS_SOCKET_UNLINK, ROOTFS_SOCKET_NAME,
    ROOTFS_DEV_NULL, ROOTFS_DEV_URANDOM,
    ROOTFS_MEMFD_CREATE, ROOTFS_MEMFD_REOPEN,
    ROOTFS_CHECKPOINT_DESKTOP_STREAM_HOLD, ROOTFS_CHECKPOINT_DESKTOP_STREAM_IMPORT,
};
typedef struct LocalNamespace LocalNamespace;
typedef struct InstanceJobs InstanceJobs;

enum { ROOT_MOUNT, HOME_MOUNT, TMP_MOUNT, ROOTFS_MOUNT_COUNT };

typedef struct {
    const char *name;
    int fd;
    int writable;
} RootfsMount;

typedef struct {
    RootfsMount mounts[ROOTFS_MOUNT_COUNT];
    char scratch[64];
    char memfd_path[64];
    int memfd_dir;
} Rootfs;

// A directory start is an owned FD tagged with the mount that supplied it.
// During a path lookup, the handle is borrowed from the caller.
typedef struct {
    int fd;
    int mount;
} RootfsHandle;

#define ROOTFS_ROOT ((RootfsHandle){.fd = -1, .mount = -1})

typedef struct {
    int error;
    int mount;
    int writable;
    int directory;
    union {
        struct stat info;
        char path[ROOTFS_PATH_MAX];
    };
} RootfsReply;

int rootfs_init(Rootfs *fs, const char *root, const char *home, int instance, const char *scratch_directory);
void rootfs_destroy(Rootfs *fs);
int rootfs_open(const Rootfs *fs, const char *path, int *mount);
// Resolve against a guest mount table and return a Darwin errno or zero.
int rootfs_query(const Rootfs *fs, enum RootfsQuery query, RootfsHandle start, const char *path,
                 RootfsHandle second, const char *other, int flags, mode_t mode, RootfsReply *reply, int *file);
int rootfs_request_open(int channel, const char *path);
int rootfs_request_memfd(int channel);
int rootfs_reopen_memfd(int channel, int source, int flags);
int rootfs_checkpoint_desktop_stream(int channel, int snapshot, uint64_t id, int connection, int *imported);
int rootfs_memfd(const Rootfs *fs, int source, int flags, int *file);
int rootfs_request(int channel, enum RootfsQuery query, const char *path, RootfsReply *reply, int *file);
int rootfs_at(int channel, enum RootfsQuery query, RootfsHandle start, const char *path,
              RootfsHandle second, const char *other, int flags, mode_t mode, RootfsReply *reply, int *file);
int rootfs_request_times(int channel, RootfsHandle start, const char *path, int flags,
                         const struct timespec times[2]);
int rootfs_apply_times(const Rootfs *fs, RootfsHandle start, const char *path, int flags,
                       const struct timespec times[2]);
int rootfs_request_socket(int channel, enum RootfsQuery query, const char *path, int socket, RootfsReply *reply);
int rootfs_socket_key(const Rootfs *fs, const char *path, char key[ROOTFS_PATH_MAX]);
int rootfs_lstat(const Rootfs *fs, const char *path, struct stat *status);
void rootfs_serve(const Rootfs *fs, int channel, LocalNamespace *local, InstanceJobs *jobs);

#endif
