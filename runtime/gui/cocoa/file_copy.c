#include "file_copy.h"

#include <copyfile.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <uuid/uuid.h>

static const int directory_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

typedef struct {
    VmiaCopyCancelled cancelled;
    void *context;
} CopyRequest;

static int cancelled(const CopyRequest *request) {
    return request->cancelled && request->cancelled(request->context);
}

static int check_copy_progress(int what, int stage, copyfile_state_t state,
                               const char *source, const char *destination, void *context) {
    (void)what;
    (void)state;
    (void)source;
    (void)destination;
    return stage == COPYFILE_PROGRESS && cancelled(context) ? COPYFILE_QUIT : COPYFILE_CONTINUE;
}

static int copy_contents(int source, int dest, CopyRequest *request) {
    if (!request->cancelled) return fcopyfile(source, dest, NULL, COPYFILE_DATA) ? errno : 0;
    copyfile_state_t state = copyfile_state_alloc();
    if (!state) return ENOMEM;
    copyfile_state_set(state, COPYFILE_STATE_STATUS_CTX, request);
    copyfile_state_set(state, COPYFILE_STATE_STATUS_CB, check_copy_progress);
    int error = fcopyfile(source, dest, state, COPYFILE_DATA) ? errno : 0;
    copyfile_state_free(state);
    return error;
}

static struct dirent *next_child(DIR *entries) {
    struct dirent *entry;
    do {
        errno = 0;
        entry = readdir(entries);
    } while (entry && (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")));
    return entry;
}

void vmia_remove_drop_item(int parent, const char *name) {
    if (!unlinkat(parent, name, 0)) return;
    int fd = openat(parent, name, directory_flags);
    if (fd < 0) return;
    DIR *entries = fdopendir(fd);
    if (!entries) { close(fd); return; }
    struct dirent *entry;
    while ((entry = next_child(entries))) vmia_remove_drop_item(fd, entry->d_name);
    closedir(entries);
    unlinkat(parent, name, AT_REMOVEDIR);
}

static int copy_node(int source, int parent, const char *name, const struct stat *staging, int *created,
                     CopyRequest *request);

static int copy_children(int source, int dest, const struct stat *staging, CopyRequest *request) {
    int fd = openat(source, ".", directory_flags);
    if (fd < 0) return errno;
    DIR *entries = fdopendir(fd);
    if (!entries) {
        int error = errno;
        close(fd);
        return error;
    }
    int error = 0;
    struct dirent *entry;
    while ((entry = next_child(entries))) {
        struct stat info;
        if (fstatat(fd, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) != 0) { error = errno; break; }
        if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) { error = EINVAL; break; }
        int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
        if (S_ISDIR(info.st_mode)) flags |= O_DIRECTORY;
        int child = openat(fd, entry->d_name, flags);
        if (child < 0) { error = errno; break; }
        int created;
        error = copy_node(child, dest, entry->d_name, staging, &created, request);
        close(child);
        if (error) break;
    }
    if (!error && !entry) error = errno;
    closedir(entries);
    return error;
}

static int copy_node(int source, int parent, const char *name, const struct stat *staging, int *created,
                     CopyRequest *request) {
    *created = 0;
    if (cancelled(request)) return ECANCELED;
    struct stat info;
    if (fstat(source, &info) != 0) return errno;
    if (S_ISREG(info.st_mode)) {
        int dest = openat(parent, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (dest < 0) return errno;
        *created = 1;
        int error = copy_contents(source, dest, request);
        if (close(dest) != 0 && !error) error = errno;
        return error;
    }
    if (!S_ISDIR(info.st_mode) || (staging && info.st_dev == staging->st_dev && info.st_ino == staging->st_ino))
        return EINVAL;
    if (mkdirat(parent, name, 0700) != 0) return errno;
    *created = 1;
    int dest = openat(parent, name, directory_flags);
    if (dest < 0) return errno;
    struct stat root;
    int error = 0;
    if (!staging && fstat(dest, &root) != 0) error = errno;
    if (!error) error = copy_children(source, dest, staging ? staging : &root, request);
    close(dest);
    return error;
}

int vmia_copy_drop_item(int source, int parent, const char *name) {
    return vmia_copy_drop_item_cancellable(source, parent, name, NULL, NULL);
}

int vmia_copy_drop_item_cancellable(int source, int parent, const char *name,
                                    VmiaCopyCancelled should_cancel, void *context) {
    if (!name || !*name || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) return EINVAL;
    uuid_t id;
    uuid_string_t identifier;
    uuid_generate_random(id);
    uuid_unparse_lower(id, identifier);
    char staging[sizeof(identifier) + sizeof(".vmia-drop-") - 1];
    snprintf(staging, sizeof(staging), ".vmia-drop-%s", identifier);
    int created;
    CopyRequest request = {should_cancel, context};
    int error = copy_node(source, parent, staging, NULL, &created, &request);
    if (!error && cancelled(&request)) error = ECANCELED;
    if (!error && renameatx_np(parent, staging, parent, name, RENAME_EXCL) != 0) error = errno;
    if (error && created) vmia_remove_drop_item(parent, staging);
    return error;
}
