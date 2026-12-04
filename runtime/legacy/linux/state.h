#ifndef VMIA_LINUX_STATE_H
#define VMIA_LINUX_STATE_H

#include "../bundle/tar.h"
#include "../core/vfs.h"

enum LinuxStateLayer { LINUX_STATE_HOME, LINUX_STATE_PACKAGES, LINUX_STATE_LAYER_COUNT };

typedef struct {
    char path[KERNEL_VFS_PATH_MAX];
    int root, whiteouts, directories[LINUX_STATE_LAYER_COUNT];
    KernelVfs *vfs;
} LinuxState;

typedef struct {
    char path[KERNEL_VFS_PATH_MAX];
    const VmTarEntry *lower;
    unsigned mode;
    int upper, masked;
} LinuxPath;

int linux_state_init(LinuxState *state);
int linux_state_open(LinuxState *state, const char *path, int flags, unsigned mode);
typedef enum { LINUX_PATH_NORMAL, LINUX_PATH_PARENTS, LINUX_PATH_LINK_SOURCE, LINUX_PATH_FOLLOW } LinuxPathMode;
int linux_state_normalize_path(LinuxState *state, const VmTar *tar, const char *cwd, const char *path,
                               LinuxPathMode mode, char *out, int *dir_required);
int linux_state_follow_links(LinuxState *state, const VmTar *tar, const char *path, int nofollow,
                             char *out, int *dir_required);
int linux_state_resolve(LinuxState *state, const VmTar *tar, const char *path, int nofollow, LinuxPath *out);
// A whiteout hides the archived entry. A file created at that path can still
// be visible in the writable layer while the archived entry stays hidden.
int linux_state_has_whiteouts(LinuxState *state);
int linux_state_lock_whiteouts(LinuxState *state);
int linux_state_hidden(LinuxState *state, const char *path);
int linux_state_whiteout(LinuxState *state, const char *path);
void linux_state_cancel_whiteout(LinuxState *state, const char *path);
int linux_state_prepare(LinuxState *state, const VmTar *tar, const LinuxPath *path, int truncate);
int linux_state_parent(LinuxState *state, const VmTar *tar, const char *path, int create, const char **leaf);

#endif
