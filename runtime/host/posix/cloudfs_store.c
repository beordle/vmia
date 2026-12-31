// The metadata engine and the object store of cloudfs in a host directory (cloudfs_store.h).

#include "host/posix/cloudfs_store.h"
#include "core/fs/cloudfs/image.h"
#include "core/linux_errno.h"
#include "host/posix/errno_map.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

enum { FILE_PATH = PATH_MAX + CLOUDFS_OBJECT_NAME + 32 };

static int failure(void) { return -(int)linux_errno_from_posix(errno); }

static int read_all(int fd, uint64_t offset, void *buffer, size_t size) {
    for (size_t done = 0; done < size;) {
        ssize_t count = pread(fd, (char *)buffer + done, size - done, (off_t)(offset + done));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count ? failure() : -LINUX_EIO;
        done += (size_t)count;
    }
    return 0;
}

static int write_all(int fd, const void *buffer, size_t size) {
    for (size_t done = 0; done < size;) {
        ssize_t count = write(fd, (const char *)buffer + done, size - done);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return failure();
        done += (size_t)count;
    }
    return 0;
}

// The name of the file `temporary` becomes `path`, for good: the directory of both is written too.
static int publish(int fd, const char *temporary, const char *path) {
    int error = fsync(fd) ? failure() : 0;
    if (close(fd) && !error) error = failure();
    if (!error && rename(temporary, path)) error = failure();
    if (error) {
        unlink(temporary);
        return error;
    }
    char directory[FILE_PATH];
    snprintf(directory, sizeof(directory), "%s", path);
    *strrchr(directory, '/') = 0;
    int parent = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (parent < 0) return failure();
    if (fsync(parent)) error = failure();
    close(parent);
    return error;
}

// ---- The metadata engine -------------------------------------------------------------------------

// A session's file: this, then its packs. In this machine's byte order: the file is this machine's.
typedef struct {
    uint64_t magic, term, version, committed_term, log_position, last_commit, pack_count;
} Head;

#define HEAD_MAGIC UINT64_C(0x3144414548434d56) // "VMCHEAD1"

typedef struct {
    int lock;
    char path[FILE_PATH];
    Head head;
    CloudfsPackRef *packs; // room for one more
} Session;

static void session_close(Session *session) {
    free(session->packs);
    if (session->lock >= 0) close(session->lock);
}

// Reads the session's file with its lock held; a session without one is new.
static int session_open(const CloudfsDirectoryStore *store, const char *name, Session *session) {
    *session = (Session){.lock = -1};
    char lock[FILE_PATH + 8];
    snprintf(session->path, sizeof(session->path), "%s/meta/%s", store->directory, name);
    snprintf(lock, sizeof(lock), "%s.lock", session->path);
    session->lock = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (session->lock < 0) return failure();
    while (flock(session->lock, LOCK_EX))
        if (errno != EINTR) return failure();
    int fd = open(session->path, O_RDONLY | O_CLOEXEC);
    if (fd < 0 && errno != ENOENT) return failure();
    int error = 0;
    struct stat status;
    if (fd < 0) session->head = (Head){.magic = HEAD_MAGIC};
    else if (!(error = read_all(fd, 0, &session->head, sizeof(session->head))) &&
             (session->head.magic != HEAD_MAGIC || fstat(fd, &status) ||
              (uint64_t)status.st_size != sizeof(Head) + session->head.pack_count * sizeof(CloudfsPackRef)))
        error = -LINUX_EIO;
    size_t packs = (size_t)session->head.pack_count;
    if (!error && !(session->packs = malloc((packs + 1) * sizeof(*session->packs)))) error = -LINUX_ENOMEM;
    if (!error && packs) error = read_all(fd, sizeof(Head), session->packs, packs * sizeof(*session->packs));
    if (fd >= 0) close(fd);
    return error;
}

static int session_write(const Session *session) {
    char temporary[FILE_PATH + 8];
    snprintf(temporary, sizeof(temporary), "%s.tmp", session->path);
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return failure();
    int error = write_all(fd, &session->head, sizeof(session->head));
    if (!error) error = write_all(fd, session->packs, (size_t)session->head.pack_count * sizeof(*session->packs));
    if (error) {
        close(fd);
        return error;
    }
    return publish(fd, temporary, session->path);
}

static int metadata_open(void *context, const char *name, CloudfsOpening *out) {
    Session session;
    int error = session_open(context, name, &session);
    if (!error) {
        ++session.head.term;
        error = session_write(&session);
        *out = (CloudfsOpening){session.head.term, session.head.version, session.head.committed_term,
                                session.head.log_position, session.head.pack_count};
    }
    session_close(&session);
    return error;
}

static int64_t metadata_manifest(void *context, const char *name, uint64_t version, uint64_t first, CloudfsPackRef *out,
                                 size_t capacity) {
    Session session;
    int64_t result = session_open(context, name, &session);
    if (!result && session.head.version != version) result = -LINUX_ESTALE;
    if (!result && first < session.head.pack_count) {
        uint64_t left = session.head.pack_count - first;
        size_t count = left < capacity ? (size_t)left : capacity;
        memcpy(out, session.packs + first, count * sizeof(*out));
        result = (int64_t)count;
    }
    session_close(&session);
    return result;
}

static int metadata_commit(void *context, const char *name, const CloudfsCommit *commit, uint64_t *version) {
    Session session;
    int error = session_open(context, name, &session);
    Head *head = &session.head;
    if (!error && head->last_commit != commit->commit) {
        if (head->term != commit->term) error = -LINUX_ESTALE;
        else if (head->version != commit->base_version) error = -LINUX_EEXIST;
        if (!error) {
            size_t kept = 0;
            for (size_t i = 0; i < head->pack_count; ++i) {
                size_t r = 0;
                while (r < commit->removed_count && commit->removed[r] != session.packs[i].id) ++r;
                if (r == commit->removed_count) session.packs[kept++] = session.packs[i];
            }
            session.packs[kept++] = commit->added;
            head->pack_count = kept;
            ++head->version;
            head->committed_term = commit->term;
            head->log_position = commit->log_position;
            head->last_commit = commit->commit;
            error = session_write(&session);
        }
    }
    *version = head->version;
    session_close(&session);
    return error;
}

// ---- The object store ----------------------------------------------------------------------------

static void object_path(char out[FILE_PATH], const CloudfsDirectoryStore *store, const char *name) {
    snprintf(out, FILE_PATH, "%s/objects/%s", store->directory, name);
}

static int objects_put(void *context, const char *name, const CloudfsSource *source) {
    char path[FILE_PATH], temporary[FILE_PATH + 8];
    object_path(path, context, name);
    // An object's directory is its session's.
    char *slash = strrchr(path, '/');
    *slash = 0;
    if (mkdir(path, 0700) && errno != EEXIST) return failure();
    *slash = '/';
    snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return failure();
    enum { PART = 256 << 10 };
    unsigned char *part = malloc(PART);
    int error = part ? 0 : -LINUX_ENOMEM;
    for (uint64_t at = 0; !error && at < source->size;) {
        size_t size = source->size - at < PART ? (size_t)(source->size - at) : PART;
        error = source->read(source->context, at, part, size);
        if (!error) error = write_all(fd, part, size);
        at += size;
    }
    free(part);
    if (error) {
        close(fd);
        unlink(temporary);
        return error;
    }
    return publish(fd, temporary, path);
}

static int objects_get(void *context, const char *name, uint64_t offset, void *buffer, size_t size) {
    char path[FILE_PATH];
    object_path(path, context, name);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return failure();
    int error = read_all(fd, offset, buffer, size);
    close(fd);
    return error;
}

static int objects_remove(void *context, const char *name) {
    char path[FILE_PATH];
    object_path(path, context, name);
    return unlink(path) && errno != ENOENT ? failure() : 0;
}

static int objects_list(void *context, const char *prefix, int (*found)(void *, const char *), void *argument) {
    // The prefix is a session's directory: "SESSION/".
    char path[FILE_PATH];
    object_path(path, context, prefix);
    DIR *directory = opendir(path);
    if (!directory) return errno == ENOENT ? 0 : failure();
    int error = 0;
    for (struct dirent *entry; !error && (entry = readdir(directory));) {
        char name[CLOUDFS_OBJECT_NAME + 256];
        if (entry->d_name[0] == '.') continue;
        snprintf(name, sizeof(name), "%s%s", prefix, entry->d_name);
        error = found(argument, name);
    }
    closedir(directory);
    return error;
}

int cloudfs_directory_store_open(CloudfsDirectoryStore *store, const char *directory, CloudfsMetadata *metadata,
                                 CloudfsObjects *objects) {
    if (strlen(directory) >= sizeof(store->directory)) return -LINUX_ENAMETOOLONG;
    strcpy(store->directory, directory);
    static const char *const parts[] = {"meta", "objects"};
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); ++i) {
        char path[FILE_PATH];
        snprintf(path, sizeof(path), "%s/%s", directory, parts[i]);
        if (mkdir(path, 0700) && errno != EEXIST) return failure();
    }
    *metadata = (CloudfsMetadata){store, metadata_open, metadata_manifest, metadata_commit};
    *objects = (CloudfsObjects){store, objects_put, objects_get, objects_remove, objects_list};
    return 0;
}
