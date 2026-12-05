#define _GNU_SOURCE
#include "session.h"
#include "checkpoint_s3.h"
#include "../core/job_control.h"
#include "../core/mm.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

enum { OBJECT_STDIO = 1, OBJECT_FILE, OBJECT_PIPE, OBJECT_MEMORY };
enum { PIPE_READ = 0, PIPE_WRITE = 1 };

typedef struct {
    uint64_t address, length, offset, data;
    uint32_t permissions, flags, object, reserved;
} DiskRegion;

typedef struct {
    uint64_t id;
    uint32_t slot, flags, object, end;
} DiskFd;

typedef struct {
    uint64_t arena, base, brk;
    uint32_t regions, fds, mask, command_size, fd_limit, reserved;
    char cwd[KERNEL_VFS_PATH_MAX], state[KERNEL_VFS_PATH_MAX], exe[KERNEL_VFS_PATH_MAX];
    char command[sizeof(((KernelVfs *)0)->cmdline)];
} DiskProcess;

typedef struct { uint64_t device, inode; int fd; } TrackedBacking;
typedef struct { int fd[2]; char *path; } RestoredObject;

_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "session format is little-endian");
_Static_assert(offsetof(LinuxSessionHeader, worker) == 112, "session directory offset");
_Static_assert(sizeof(LinuxSessionWorker) == 32, "session directory entry size");
_Static_assert(sizeof(DiskFd) == 24 && sizeof(DiskRegion) == 48, "session record widths");
_Static_assert(sizeof(LinuxSessionWait) == 56, "session wait record width");

static const char magic[8] = {'V','M','I','A','S','E','S','1'};
static int image = -1;
static bool image_lazy;
static bool image_remote;
static bool image_portable;
static unsigned char *worker_metadata[LINUX_SESSION_WORKERS];
static const char *destination;
static char temporary[KERNEL_VFS_PATH_MAX];
static TrackedBacking backing[LINUX_SESSION_OBJECTS];
static unsigned backed;
static RestoredObject targets[LINUX_SESSION_OBJECTS];
static unsigned targets_opened;

LinuxSession *linux_session;
unsigned linux_session_worker;

static int io_at(void *bytes, size_t size, uint64_t offset, int writing) {
    if (image_remote) return writing ? -EROFS : linux_s3_read(bytes, size, offset, false);
    unsigned char *buffer = bytes;
    while (size) {
        ssize_t count = writing ? pwrite(image, buffer, size, (off_t)offset) :
                                  pread(image, buffer, size, (off_t)offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count < 0 ? -errno : -EINVAL;
        buffer += count;
        offset += count;
        size -= (size_t)count;
    }
    return 0;
}

static bool valid_data(uint64_t offset, uint64_t size, uint64_t end) {
    return offset >= sizeof(LinuxSessionHeader) && offset <= end && size <= end - offset;
}

static int read_data(void *bytes, size_t size, uint64_t offset) {
    return valid_data(offset, size, linux_session->header.length) ? io_at(bytes, size, offset, 0) : -EINVAL;
}

enum { SESSION_VERSION = 4 };
enum { S3_METADATA_RANGE_MAX = 2 * 1024 * 1024 };
#define DISK_THREAD_SIZE offsetof(LinuxSessionThread, xsave.data)

static int fetch_worker_metadata(unsigned index, const LinuxSessionWorker *worker, uint64_t page) {
    uint64_t length = worker->end - worker->first;
    uint64_t limit = sizeof(DiskProcess) + (uint64_t)worker->threads * (DISK_THREAD_SIZE + LINUX_XSAVE_LIMIT) +
        (LINUX_GUEST_IMAGE_SIZE / page) * sizeof(DiskRegion) + GUEST_FD_LIMIT * sizeof(DiskFd);
    if (length > limit) return -EINVAL;
    unsigned char *buffer = malloc((size_t)length);
    if (!buffer) return -ENOMEM;
    for (uint64_t done = 0; done < length;) {
        uint64_t remaining = length - done;
        size_t size = remaining > S3_METADATA_RANGE_MAX ? S3_METADATA_RANGE_MAX : (size_t)remaining;
        int error = read_data(buffer + done, size, worker->first + done);
        if (error) { free(buffer); return error; }
        done += size;
    }
    // Worker records are contiguous in the snapshot and are inherited by the restored
    // processes. Private pages and shared object bytes live outside these records.
    worker_metadata[index] = buffer;
    return 0;
}

static int read_worker_metadata(unsigned index, void *bytes, size_t size, uint64_t offset) {
    const LinuxSessionWorker *worker = &linux_session->header.worker[index];
    if (offset < worker->first || offset > worker->end || size > worker->end - offset) return -EINVAL;
    if (!size) return 0;
    if (!image_remote) return read_data(bytes, size, offset);
    memcpy(bytes, worker_metadata[index] + (offset - worker->first), size);
    return 0;
}

static int read_thread(unsigned index, LinuxSessionThread *thread, uint64_t *cursor, uint64_t end) {
    if (*cursor > end || DISK_THREAD_SIZE > end - *cursor) return -EINVAL;
    int error = read_worker_metadata(index, thread, DISK_THREAD_SIZE, *cursor);
    if (error) return error;
    *cursor += DISK_THREAD_SIZE;
    return thread->xsave.size <= LINUX_XSAVE_LIMIT && thread->xsave.size <= end - *cursor ? 0 : -EINVAL;
}

static int append_bytes(const void *bytes, size_t size, uint64_t *offset) {
    *offset = linux_session->cursor;
    if (size > INT64_MAX - *offset) return -EFBIG;
    int error = io_at((void *)bytes, size, *offset, 1);
    if (!error) linux_session->cursor += size;
    return error;
}

static int append_fd(int fd, uint64_t size, uint64_t *offset, int stream) {
    unsigned char buffer[32768];
    *offset = linux_session->cursor;
    for (uint64_t done = 0; done < size;) {
        size_t available = size - done < sizeof(buffer) ? (size_t)(size - done) : sizeof(buffer);
        ssize_t got = stream ? read(fd, buffer, available) : pread(fd, buffer, available, (off_t)done);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return got < 0 ? -errno : -EIO;
        uint64_t written;
        int error = append_bytes(buffer, (size_t)got, &written);
        if (error) return error;
        done += (uint64_t)got;
    }
    return 0;
}

static int copy_to_fd(int fd, uint64_t from, uint64_t size, int stream) {
    unsigned char buffer[32768];
    for (uint64_t done = 0; done < size;) {
        size_t amount = size - done < sizeof(buffer) ? (size_t)(size - done) : sizeof(buffer);
        int error = read_data(buffer, amount, from + done);
        if (error) return error;
        for (size_t used = 0; used < amount;) {
            ssize_t count = stream ? write(fd, buffer + used, amount - used) :
                                     pwrite(fd, buffer + used, amount - used, (off_t)(done + used));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0) return count < 0 ? -errno : -EIO;
            used += (size_t)count;
        }
        done += amount;
    }
    return 0;
}

static int setup_gate(void) {
    LinuxSession *control = mmap(NULL, sizeof(*control), PROT_READ | PROT_WRITE,
                                 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (control == MAP_FAILED) return -errno;
    pthread_mutexattr_t lock;
    pthread_condattr_t condition;
    pthread_mutexattr_init(&lock);
    pthread_condattr_init(&condition);
    int error = pthread_mutexattr_setpshared(&lock, PTHREAD_PROCESS_SHARED);
    if (!error) error = pthread_condattr_setpshared(&condition, PTHREAD_PROCESS_SHARED);
    if (!error) error = pthread_condattr_setclock(&condition, CLOCK_MONOTONIC);
    if (!error) error = pthread_mutex_init(&control->gate, &lock);
    if (!error) error = pthread_mutex_init(&control->io, &lock);
    if (!error) error = pthread_cond_init(&control->changed, &condition);
    pthread_mutexattr_destroy(&lock);
    pthread_condattr_destroy(&condition);
    if (error) { munmap(control, sizeof(*control)); return -error; }
    linux_session = control;
    return 0;
}

static int check_header(const LinuxLaunch *launch, GuestMachine machine, size_t page, uint64_t length) {
    LinuxSessionHeader *h = &linux_session->header;
    if (!memcmp(h->magic, magic, sizeof(magic)) && h->version != SESSION_VERSION) {
        fprintf(stderr, "vmia: unsupported Linux session checkpoint format version %u\n", h->version);
        return -EINVAL;
    }
    if (memcmp(h->magic, magic, sizeof(magic)) || h->length != length ||
        h->machine != machine || h->page != page || h->reserved ||
        !h->workers || h->workers > LINUX_SESSION_WORKERS || h->objects > LINUX_SESSION_OBJECTS ||
        memcmp(&h->bundle, &launch->bundle, sizeof(h->bundle))) return -EINVAL;
    if ((h->hwcap & ~getauxval(AT_HWCAP)) || (h->hwcap2 & ~getauxval(AT_HWCAP2))) return -ENOTSUP;
    if (h->worker[0].parent != 1) return -EINVAL;
    unsigned threads = 0;
    uint32_t tids[LINUX_SESSION_WORKERS * LINUX_SESSION_THREADS];
    for (unsigned i = 0; i < h->workers; ++i) {
        LinuxSessionWorker w = h->worker[i];
        if (w.pid <= 1 || w.pid > INT32_MAX || !w.threads || w.threads > LINUX_SESSION_THREADS ||
            w.flags ||
            (i && (w.parent <= 1 || w.parent > INT32_MAX)) ||
            w.first < sizeof(*h) || w.first >= w.end || w.end > length) return -EINVAL;
        for (unsigned j = 0; j < i; ++j) {
            if (h->worker[j].first < w.end && w.first < h->worker[j].end) return -EINVAL;
        }
        if (image_remote) {
            int error = fetch_worker_metadata(i, &w, page);
            if (error) return error;
        }
        uint64_t cursor = w.first + sizeof(DiskProcess);
        for (unsigned j = 0; j < w.threads; ++j) {
            LinuxSessionThread thread = {0};
            int error = read_thread(i, &thread, &cursor, w.end);
            if (error) return error;
            uint32_t tid = thread.tid;
            if (tid <= 1 || tid > INT32_MAX || (!j && tid != w.pid)) return -EINVAL;
            for (unsigned previous = 0; previous < threads; ++previous)
                if (tids[previous] == tid) return -EINVAL;
            tids[threads++] = tid;
            cursor += thread.xsave.size;
        }
    }
    GuestJobs jobs = {0};
    int error = 0;
    for (unsigned i = 0; i < h->workers && !error; ++i)
        error = guest_jobs_start(&jobs, (int32_t)h->worker[i].pid, i ? (int32_t)h->worker[i].parent : 0);
    guest_jobs_destroy(&jobs);
    if (error) return -error;
    session_checkpoint_begin_restore(&linux_session->core, h->workers, threads);
    return 0;
}

int linux_session_open(const LinuxLaunch *launch, GuestMachine machine, size_t page) {
    int error = setup_gate();
    if (error) return error;
    LinuxSessionHeader *h = &linux_session->header;
    if (launch->restore_input) {
        if (!strncmp(launch->restore_input, "s3://", 5)) {
            uint64_t length;
            if (launch->eager_restore || launch->pager != LINUX_PAGER_USERFAULTFD) return -EINVAL;
            error = linux_s3_open(launch->restore_input + 5, &length);
            if (error) return error;
            if (length < sizeof(*h)) return -EINVAL;
            image_remote = true;
            error = io_at(h, sizeof(*h), 0, 0);
            if (error) return error;
            if (h->version != SESSION_VERSION) return -ENOTSUP;
            return check_header(launch, machine, page, length);
        }
        image = open(launch->restore_input, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (image < 0) return -errno;
        struct stat st;
        if (fstat(image, &st)) return -errno;
        if (!S_ISREG(st.st_mode) || st.st_size < (off_t)sizeof(*h)) return -EINVAL;
        error = io_at(h, sizeof(*h), 0, 0);
        if (error) return error;
        image_lazy = !launch->eager_restore && linux_checkpoint_can_map(image);
        image_portable = launch->pager == LINUX_PAGER_PORTABLE;
        if (image_portable && !image_lazy) return -ENOTSUP;
        if (image_lazy) (void)posix_fadvise(image, 0, 0, POSIX_FADV_RANDOM);
        return check_header(launch, machine, page, (uint64_t)st.st_size);
    }
    destination = launch->checkpoint_output;
    int count = snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", destination);
    if (count < 0 || (size_t)count >= sizeof(temporary)) return -ENAMETOOLONG;
    image = mkstemp(temporary);
    if (image < 0) {
        temporary[0] = 0;
        return -errno;
    }
    if (fcntl(image, F_SETFD, FD_CLOEXEC)) return -errno;
    memcpy(h->magic, magic, sizeof(magic));
    h->version = SESSION_VERSION;
    h->machine = machine;
    h->page = (uint32_t)page;
    h->bundle = launch->bundle;
    h->hwcap = getauxval(AT_HWCAP);
    h->hwcap2 = getauxval(AT_HWCAP2);
    linux_session->cursor = sizeof(*h);
    atomic_store(&linux_session->next_description, 4);
    session_checkpoint_add_worker(&linux_session->core, LINUX_SESSION_WORKERS);
    linux_session->header.worker[0] = (LinuxSessionWorker){.pid = (uint32_t)getpid(), .parent = 1};
    linux_session->host_pid[0] = getpid();
    return 0;
}

uint64_t linux_session_fd_id(void) {
    return atomic_fetch_add_explicit(&linux_session->next_description, 1, memory_order_relaxed);
}

int linux_session_track_mapping(int host) {
    struct stat st;
    if (fstat(host, &st)) return -errno;
    for (unsigned i = 0; i < backed; ++i)
        if (backing[i].device == (uint64_t)st.st_dev && backing[i].inode == (uint64_t)st.st_ino) return 0;
    char path[48], name[256];
    snprintf(path, sizeof(path), "/proc/self/fd/%d", host);
    ssize_t length = readlink(path, name, sizeof(name));
    // Only a session-owned memfd can be consistently captured by this backend.
    if (length < 7 || memcmp(name, "/memfd:", 7)) return 0;
    if (backed == LINUX_SESSION_OBJECTS) return -EMFILE;
    int copy = fcntl(host, F_DUPFD_CLOEXEC, 3);
    if (copy < 0) return -errno;
    backing[backed++] = (TrackedBacking){st.st_dev, st.st_ino, copy};
    return 0;
}

static int object_slot(uint32_t kind, uint64_t key, uint64_t device, uint64_t inode) {
    LinuxSessionHeader *h = &linux_session->header;
    for (unsigned i = 0; i < h->objects; ++i) {
        LinuxSessionObject *object = &h->object[i];
        if (object->kind == kind && object->key == key && object->device == device && object->inode == inode)
            return (int)i;
    }
    if (h->objects == LINUX_SESSION_OBJECTS) return -E2BIG;
    unsigned index = h->objects++;
    h->object[index] = (LinuxSessionObject){.kind = kind, .key = key, .device = device, .inode = inode};
    return (int)index;
}

static int capture_pipe(LinuxSessionObject *object, int fd, int end, int flags) {
    if (flags & O_NONBLOCK) object->flags |= 1u << end;
    if (end != PIPE_READ || object->offset) return 0;
    int readable;
    if (ioctl(fd, FIONREAD, &readable)) return -errno;
    if (readable < 0) return -EINVAL;
    if (!readable) {
        object->offset = linux_session->cursor;
        return 0;
    }
    int temporary_pipe[2];
    if (pipe2(temporary_pipe, O_CLOEXEC | O_NONBLOCK)) return -errno;
    int error = 0;
    int capacity = fcntl(temporary_pipe[1], F_GETPIPE_SZ);
    if (capacity < 0 || (capacity < readable && fcntl(temporary_pipe[1], F_SETPIPE_SZ, readable) < 0))
        error = -errno;
    ssize_t copied = error ? 0 : tee(fd, temporary_pipe[1], (size_t)readable, SPLICE_F_NONBLOCK);
    if (!error && copied != readable) error = copied < 0 ? -errno : -EIO;
    if (!error) error = append_fd(temporary_pipe[0], (uint64_t)readable, &object->offset, 1);
    close(temporary_pipe[0]);
    close(temporary_pipe[1]);
    if (!error) object->size = (uint64_t)readable;
    return error;
}

static int capture_fd(int slot, DiskFd *out) {
    GuestFdTable *files = &vmia_linux_files.table;
    const GuestFileDescription *description = guest_fd_file(files, slot);
    const GuestFdResource *resource = guest_file_resource(description);
    uint64_t id = guest_file_id(description);
    int host = linux_native_fd(resource);
    if (!id || host < 0) return -ENOTSUP;
    *out = (DiskFd){.slot = (uint32_t)slot, .flags = guest_fd_get_flags(files, slot), .id = id};
    if (id <= 3) {
        int index = object_slot(OBJECT_STDIO, id, 0, 0);
        if (index < 0) return index;
        out->object = (uint32_t)index;
        return 0;
    }
    struct stat st;
    if (fstat(host, &st)) return -errno;
    int flags = fcntl(host, F_GETFL);
    if (flags < 0) return -errno;
    uint32_t kind;
    if (S_ISFIFO(st.st_mode) && !resource->metadata &&
        ((flags & O_ACCMODE) == O_RDONLY || (flags & O_ACCMODE) == O_WRONLY)) kind = OBJECT_PIPE;
    else if (S_ISREG(st.st_mode) && resource->metadata && (flags & O_ACCMODE) == O_RDONLY &&
             !(flags & O_PATH)) kind = OBJECT_FILE;
    else return -ENOTSUP;
    int index = object_slot(kind, kind == OBJECT_FILE ? id : 0, st.st_dev, st.st_ino);
    if (index < 0) return index;
    LinuxSessionObject *object = &linux_session->header.object[index];
    out->object = (uint32_t)index;
    if (kind == OBJECT_PIPE) {
        out->end = (flags & O_ACCMODE) == O_RDONLY ? PIPE_READ : PIPE_WRITE;
        return capture_pipe(object, host, (int)out->end, flags);
    }
    if (object->offset) return 0;
    off_t position = lseek(host, 0, SEEK_CUR);
    if (position < 0) return -errno;
    object->position = (uint64_t)position;
    object->flags = (unsigned)flags & O_NONBLOCK;
    object->bytes = (uint64_t)st.st_size;
    object->mtime_sec = (uint64_t)st.st_mtim.tv_sec;
    object->mtime_nsec = (uint64_t)st.st_mtim.tv_nsec;
    object->ctime_sec = (uint64_t)st.st_ctim.tv_sec;
    object->ctime_nsec = (uint64_t)st.st_ctim.tv_nsec;
    object->size = strlen(resource->metadata) + 1;
    return append_bytes(resource->metadata, (size_t)object->size, &object->offset);
}

const GuestFileDescription *linux_session_find_description(uint64_t id) {
    const GuestFdTable *files = &vmia_linux_files.table;
    for (int slot = 0; slot < GUEST_FD_LIMIT; ++slot) {
        const GuestFileDescription *file = guest_fd_file(files, slot);
        if (file && guest_file_id(file) == id) return file;
    }
    return NULL;
}

int linux_session_pipe_reader(const GuestFileDescription *file) {
    if (!file || guest_file_id(file) <= 3) return -1;
    const GuestFdResource *resource = guest_file_resource(file);
    int fd = linux_native_fd(resource);
    struct stat st;
    if (fd < 0 || resource->metadata || fstat(fd, &st) || !S_ISFIFO(st.st_mode)) return -1;
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && (flags & O_ACCMODE) == O_RDONLY ? fd : -1;
}

static int validate_wait(const LinuxSessionWait *wait, const GuestMemory *memory) {
    switch (wait->kind) {
    case SESSION_WAIT_NONE:
        return memcmp(wait, &(LinuxSessionWait){0}, sizeof(*wait)) ? -EINVAL : 0;
    case SESSION_WAIT_PIPE_READ:
        if (wait->flags || wait->mask || wait->completed || wait->deadline_sec || wait->deadline_nsec ||
            !wait->length || wait->length > INT32_MAX || linux_session_pipe_reader(
                linux_session_find_description(wait->description)) < 0 ||
            !guest_memory_prefix(memory, (GuestAddress){wait->address}, (size_t)wait->length, GUEST_WRITE))
            return -EINVAL;
        return 0;
    case SESSION_WAIT_FUTEX:
        if (wait->address & 3 || !wait->mask || wait->completed > 1 || !wait->order || wait->expected > UINT32_MAX ||
            wait->flags & ~(SESSION_WAIT_TIMED | SESSION_WAIT_REALTIME | SESSION_WAIT_PRIVATE) ||
            (!(wait->flags & SESSION_WAIT_TIMED) && (wait->deadline_sec || wait->deadline_nsec)) ||
            wait->deadline_sec < 0 || wait->deadline_nsec < 0 || wait->deadline_nsec >= 1000000000 ||
            guest_memory_prefix(memory, (GuestAddress){wait->address}, sizeof(uint32_t), GUEST_READ) != sizeof(uint32_t))
            return -EINVAL;
        return 0;
    default:
        return -EINVAL;
    }
}

static int capture_region(const GuestRegion *region, DiskRegion *out) {
    *out = (DiskRegion){.address = region->start.value, .length = region->size,
                        .permissions = region->permissions, .flags = region->flags, .offset = region->offset};
    if (region->flags & GUEST_MAP_SHARED) {
        int host = -1;
        for (unsigned i = 0; i < backed; ++i)
            if (backing[i].device == region->backing.device && backing[i].inode == region->backing.inode)
                host = backing[i].fd;
        if (host < 0) return -ENOTSUP;
        int index = object_slot(OBJECT_MEMORY, 0, region->backing.device, region->backing.inode);
        if (index < 0) return index;
        out->object = (uint32_t)index;
        LinuxSessionObject *object = &linux_session->header.object[index];
        if (object->offset) return 0;
        struct stat st;
        if (fstat(host, &st)) return -errno;
        if (st.st_size < 0 || (uint64_t)st.st_size > LINUX_GUEST_IMAGE_SIZE) return -EFBIG;
        object->size = (uint64_t)st.st_size;
        return append_fd(host, object->size, &object->offset, 0);
    }
    // Private file mappings need to preserve their bytes and mapping identity.
    if (region->flags & GUEST_MAP_FILE) return -ENOTSUP;
    uint64_t mask = linux_session->header.page - 1;
    if (linux_session->cursor > INT64_MAX - mask) return -EFBIG;
    linux_session->cursor = (linux_session->cursor + mask) & ~mask;
    void *base = (void *)(uintptr_t)region->start.value;
    int prot = (int)mm_linux_prot_from_perms(region->permissions);
    if (!(prot & PROT_READ) && mprotect(base, region->size, prot | PROT_READ)) return -errno;
    int error = append_bytes(base, (size_t)region->size, &out->data);
    if (!(prot & PROT_READ) && mprotect(base, region->size, prot) && !error) error = -errno;
    return error;
}

int linux_session_save_worker(unsigned index, uintptr_t arena, const LinuxMemory *memory,
                              const LinuxSessionThread *threads, unsigned count, const char **detail) {
    LinuxFiles *fs = &vmia_linux_files;
    if (!count || count > LINUX_SESSION_THREADS || memory->guest.region_count > UINT32_MAX) return -E2BIG;
    DiskProcess process = {.arena = arena, .base = memory->base, .brk = memory->brk,
        .regions = (uint32_t)memory->guest.region_count, .command_size = (uint32_t)fs->vfs.cmdline_len,
        .fd_limit = (uint32_t)fs->table.soft_limit};
    process.mask = umask(0);
    umask(process.mask);
    strcpy(process.cwd, fs->cwd);
    strcpy(process.state, fs->state.path);
    strcpy(process.exe, fs->vfs.exe_path);
    memcpy(process.command, fs->vfs.cmdline, process.command_size);
    DiskRegion *regions = calloc(process.regions, sizeof(*regions));
    if (!regions) return -ENOMEM;
    DiskFd *fds = calloc(GUEST_FD_LIMIT, sizeof(*fds));
    if (!fds) { free(regions); return -ENOMEM; }

    pthread_mutex_lock(&linux_session->io);
    int error = 0;
    *detail = "blocked thread";
    for (unsigned i = 0; i < count && !error; ++i) error = validate_wait(&threads[i].wait, &memory->guest);
    if (error) goto out;
    *detail = "file descriptor";
    for (int slot = 0; slot < GUEST_FD_LIMIT && !error; ++slot) {
        if (!guest_fd_file(&fs->table, slot)) continue;
        error = capture_fd(slot, &fds[process.fds]);
        if (!error) ++process.fds;
        else fprintf(stderr, "vmia: checkpoint guest %ld fd %d: %s\n", (long)getpid(), slot, strerror(-error));
    }
    if (!error) *detail = "memory mapping";
    for (uint32_t i = 0; i < process.regions && !error; ++i)
        error = capture_region(&memory->guest.regions[i], &regions[i]);
    if (!error) {
        *detail = "worker state";
        LinuxSessionWorker *worker = &linux_session->header.worker[index];
        worker->threads = count;
        uint64_t cursor;
        error = append_bytes(&process, sizeof(process), &worker->first);
        for (unsigned i = 0; !error && i < count; ++i) {
            error = append_bytes(&threads[i], DISK_THREAD_SIZE, &cursor);
            if (!error) error = append_bytes(threads[i].xsave.data, threads[i].xsave.size, &cursor);
        }
        if (!error) error = append_bytes(regions, process.regions * sizeof(*regions), &cursor);
        if (!error) error = append_bytes(fds, process.fds * sizeof(*fds), &cursor);
        worker->end = linux_session->cursor;
    }
out:
    pthread_mutex_unlock(&linux_session->io);
    free(fds);
    free(regions);
    return error;
}

int linux_session_publish(void) {
    LinuxSessionHeader *h = &linux_session->header;
    h->workers = linux_session->core.workers;
    h->length = linux_session->cursor;
    int error = io_at(h, sizeof(*h), 0, 1);
    if (!error && fsync(image)) error = -errno;
    if (!error && link(temporary, destination)) error = -errno;
    linux_session_discard();
    return error;
}

void linux_session_discard(void) {
    if (image_remote) {
        for (unsigned i = 0; i < LINUX_SESSION_WORKERS; ++i) {
            free(worker_metadata[i]);
            worker_metadata[i] = NULL;
        }
    }
    if (image >= 0) {
        close(image);
        image = -1;
    }
    if (temporary[0]) {
        unlink(temporary);
        temporary[0] = 0;
    }
}

int linux_session_wait(void) {
    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC, &deadline)) return -errno;
    deadline.tv_sec += 10;
    int error = pthread_cond_timedwait(&linux_session->changed, &linux_session->gate, &deadline);
    return error ? -error : 0;
}

static int open_regular(const LinuxSessionObject *object, RestoredObject *target) {
    if (!object->size || object->size > KERNEL_VFS_PATH_MAX || object->flags & ~O_NONBLOCK ||
        object->position > INT64_MAX) return -EINVAL;
    target->path = malloc((size_t)object->size);
    if (!target->path) return -ENOMEM;
    int error = read_data(target->path, (size_t)object->size, object->offset);
    if (error) return error;
    // Resolve the recorded guest path via the existing rootfs provider.
    char normalized[KERNEL_VFS_PATH_MAX];
    if (target->path[0] != '/' || strnlen(target->path, (size_t)object->size) != object->size - 1 ||
        kernel_vfs_normalize("/", target->path, normalized, sizeof(normalized), NULL) ||
        strcmp(normalized, target->path)) return -EINVAL;
    int host = linux_state_open(&vmia_linux_files.state, target->path,
                                O_RDONLY | O_NOFOLLOW | O_NONBLOCK, 0);
    if (host < 0) return host;
    target->fd[0] = host;
    struct stat st;
    if (fstat(host, &st)) return -errno;
    if (!S_ISREG(st.st_mode) || object->device != (uint64_t)st.st_dev || object->inode != (uint64_t)st.st_ino ||
        object->bytes != (uint64_t)st.st_size || object->mtime_sec != (uint64_t)st.st_mtim.tv_sec ||
        object->mtime_nsec != (uint64_t)st.st_mtim.tv_nsec || object->ctime_sec != (uint64_t)st.st_ctim.tv_sec ||
        object->ctime_nsec != (uint64_t)st.st_ctim.tv_nsec) return -ESTALE;
    if (lseek(host, (off_t)object->position, SEEK_SET) < 0 || fcntl(host, F_SETFL, (int)object->flags)) return -errno;
    return 0;
}

static int open_pipe(const LinuxSessionObject *object, RestoredObject *target) {
    if (object->size > INT32_MAX || object->flags & ~3u) return -EINVAL;
    if (pipe2(target->fd, O_CLOEXEC | O_NONBLOCK)) return -errno;
    int capacity = fcntl(target->fd[1], F_GETPIPE_SZ);
    if (capacity < 0 || ((uint64_t)capacity < object->size &&
                         fcntl(target->fd[1], F_SETPIPE_SZ, (int)object->size) < 0)) return -errno;
    int error = copy_to_fd(target->fd[1], object->offset, object->size, 1);
    for (unsigned end = 0; end < 2 && !error; ++end)
        if (fcntl(target->fd[end], F_SETFL, (object->flags & (1u << end)) ? O_NONBLOCK : 0)) error = -errno;
    return error;
}

int linux_session_open_objects(void) {
    const LinuxSessionHeader *h = &linux_session->header;
    for (unsigned i = 0; i < h->objects; ++i) {
        RestoredObject *target = &targets[i];
        const LinuxSessionObject *object = &h->object[i];
        *target = (RestoredObject){.fd = {-1, -1}};
        targets_opened = i + 1;
        int error;
        switch (object->kind) {
        case OBJECT_STDIO:
            if (!object->key || object->key > 3) return -EINVAL;
            target->fd[0] = fcntl((int)object->key - 1, F_DUPFD_CLOEXEC, 3);
            if (target->fd[0] < 0) return -errno;
            error = 0;
            break;
        case OBJECT_FILE: error = open_regular(object, target); break;
        case OBJECT_PIPE: error = open_pipe(object, target); break;
        case OBJECT_MEMORY:
            if (object->size > LINUX_GUEST_IMAGE_SIZE) return -EINVAL;
            target->fd[0] = memfd_create("vmia-restored", MFD_CLOEXEC);
            if (target->fd[0] < 0 || ftruncate(target->fd[0], (off_t)object->size)) return -errno;
            error = copy_to_fd(target->fd[0], object->offset, object->size, 0);
            break;
        default: return -EINVAL;
        }
        if (error) return error;
    }
    // Start each worker with its own connection pool, opened after fork.
    if (image_remote) linux_s3_disconnect();
    return 0;
}

void linux_session_close_objects(void) {
    for (unsigned i = 0; i < targets_opened; ++i) {
        RestoredObject *object = &targets[i];
        for (unsigned end = 0; end < 2; ++end)
            if (object->fd[end] >= 0) close(object->fd[end]);
        free(object->path);
    }
    targets_opened = 0;
}

static int load_region(LinuxMemory *memory, const DiskRegion *r, uint64_t payload_end, uint64_t *previous_end) {
    const uint64_t mask = memory->guest.page_size - 1;
    if (!r->length || ((r->address | r->length) & mask) || r->reserved ||
        r->permissions & ~(GUEST_READ | GUEST_WRITE | GUEST_EXEC) ||
        !mm_range_free(&memory->guest, r->address, r->length)) return -EINVAL;
    unsigned prot = mm_linux_prot_from_perms(r->permissions);
    if (r->flags == (GUEST_MAP_FILE | GUEST_MAP_SHARED)) {
        if (r->object >= targets_opened || linux_session->header.object[r->object].kind != OBJECT_MEMORY)
            return -EINVAL;
        uint64_t size = linux_session->header.object[r->object].size;
        if (r->offset >= size || r->length - memory->guest.page_size >= size - r->offset) return -EINVAL;
        int64_t result = linux_memory_map(memory, (uint64_t[6]){r->address, r->length, prot,
            MAP_SHARED | MAP_FIXED_NOREPLACE, 0, r->offset}, targets[r->object].fd[0], NULL, 0, 0);
        return result < 0 ? (int)result : 0;
    }
    if (r->flags != GUEST_MAP_ANONYMOUS && r->flags != 0) return -EINVAL;
    if (!valid_data(r->data, r->length, payload_end)) return -EINVAL;
    if ((r->data & mask) || r->data < *previous_end) return -EINVAL;
    *previous_end = r->data + r->length;
    GuestRegion region = {.start = {r->address}, .size = r->length, .permissions = r->permissions,
                          .flags = GUEST_MAP_ANONYMOUS};
    if (image_remote) return linux_s3_pager_map(memory, region, r->data);
    return linux_checkpoint_restore_region(image, r->data, region, image_lazy, memory);
}

static void page_read_failed(int error) {
    if (!atomic_exchange(&linux_session->page_error, error)) {
        fprintf(stderr, "vmia: S3 page restore for guest %u: %s\n",
                linux_session->header.worker[linux_session_worker].pid, strerror(-error));
        (void)kill(0, SIGKILL);
    }
    _exit(125);
}

static int load_fds(const DiskFd *fds, uint32_t count) {
    GuestFdTable *files = &vmia_linux_files.table;
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd)
        if (guest_fd_file(files, fd)) guest_fd_close(files, fd);
    for (uint32_t i = 0; i < count; ++i) {
        DiskFd fd = fds[i];
        if (!fd.id || fd.slot >= GUEST_FD_LIMIT || fd.flags & ~GUEST_FD_CLOEXEC ||
            fd.object >= targets_opened || fd.end > 1 || guest_fd_file(files, (int)fd.slot))
            return -EINVAL;
        if (fd.end && linux_session->header.object[fd.object].kind != OBJECT_PIPE) return -EINVAL;
        if (linux_session->header.object[fd.object].kind == OBJECT_MEMORY) return -EINVAL;
        GuestFileDescription *alias = NULL;
        for (uint32_t j = 0; j < i; ++j) {
            if (fds[j].id != fd.id) continue;
            if (fds[j].object != fd.object || fds[j].end != fd.end) return -EINVAL;
            alias = guest_fd_file(files, (int)fds[j].slot);
            break;
        }
        int result = alias ? guest_fd_install_description(files, (int)fd.slot, alias, fd.flags) :
            linux_files_install_native((int)fd.slot, targets[fd.object].fd[fd.end], fd.flags, targets[fd.object].path);
        if (result < 0) return result;
        guest_file_set_id(guest_fd_file(files, (int)fd.slot), fd.id);
    }
    return 0;
}

int linux_session_load_worker(unsigned index, uintptr_t *arena, LinuxMemory *memory,
                              LinuxSessionThread *threads, const char **detail) {
    const LinuxSessionHeader *h = &linux_session->header;
    const LinuxSessionWorker *worker = &h->worker[index];
    DiskProcess process;
    *detail = "worker state";
    int error = read_worker_metadata(index, &process, sizeof(process), worker->first);
    if (error) return error;
    if (process.reserved || process.mask > 0777 || process.command_size > sizeof(process.command) ||
        process.fd_limit > GUEST_FD_LIMIT || process.regions > LINUX_GUEST_IMAGE_SIZE / h->page ||
        process.fds > GUEST_FD_LIMIT ||
        (process.command_size && process.command[process.command_size - 1]) ||
        !memchr(process.cwd, 0, sizeof(process.cwd)) || process.cwd[0] != '/' ||
        !memchr(process.exe, 0, sizeof(process.exe)) || process.exe[0] != '/' ||
        !memchr(process.state, 0, sizeof(process.state)) || strcmp(process.state, vmia_linux_files.state.path) ||
        !process.arena || (process.arena & (LINUX_GUEST_ARENA_SIZE - 1)) ||
        process.arena > UINTPTR_MAX - LINUX_GUEST_ARENA_SIZE ||
        (process.base != process.arena && process.base != process.arena + LINUX_GUEST_IMAGE_SIZE) ||
        process.brk < process.base || process.brk > process.base + LINUX_GUEST_HEAP_SIZE) return -EINVAL;
    uint64_t cursor = worker->first + sizeof(process);
    uint64_t region_bytes = process.regions * sizeof(DiskRegion);
    uint64_t fd_bytes = process.fds * sizeof(DiskFd);
    *detail = "guest register state";
    for (unsigned i = 0; i < worker->threads; ++i) {
        LinuxSessionThread *t = &threads[i];
        error = read_thread(index, t, &cursor, worker->end);
        if (error) return error;
        if (t->xsave.size) {
            t->xsave.data = malloc(t->xsave.size);
            if (!t->xsave.data) return -ENOMEM;
            if ((error = read_worker_metadata(index, t->xsave.data, t->xsave.size, cursor))) return error;
        }
        if ((error = linux_xsave_prepare(&t->registers, &t->xsave))) return error;
        cursor += t->xsave.size;
    }
    if (cursor > worker->end || region_bytes + fd_bytes != worker->end - cursor) return -EINVAL;
    *detail = "guest address space";
    error = linux_memory_reserve_at(process.arena);
    if (error) return error;
    *arena = process.arena;
    linux_memory_init(memory, process.base, h->page);
    memory->brk = process.brk;
    if (image_portable) {
        *detail = "local checkpoint pager";
        if ((error = linux_memory_enable_pager(memory))) return error;
    }
    if (image_remote) {
        *detail = "S3 userfaultfd";
        if ((error = linux_s3_pager_prepare(h->page, process.regions))) return error;
    }
    *detail = "guest private and shared mappings";
    uint64_t previous_end = 0;
    if (image_remote) {
        // Capture writes each worker's private payload before its records,
        // after all bytes of the preceding worker. The workers may finish in
        // an order different from the process directory.
        for (unsigned i = 0; i < h->workers; ++i)
            if (h->worker[i].end <= worker->first && h->worker[i].end > previous_end)
                previous_end = h->worker[i].end;
    }
    for (uint32_t i = 0; i < process.regions; ++i) {
        DiskRegion region;
        error = read_worker_metadata(index, &region, sizeof(region), cursor);
        if (!error) error = load_region(memory, &region, worker->first, &previous_end);
        if (error) return error;
        cursor += sizeof(region);
    }
    *detail = "guest thread state";
    uint64_t reserved_signals = (UINT64_C(1) << (SIGSYS - 1)) | (UINT64_C(1) << (SIGKILL - 1)) |
                                (UINT64_C(1) << (SIGSTOP - 1));
    for (unsigned i = 0; i < worker->threads; ++i) {
        const LinuxSessionThread *t = &threads[i];
        uint64_t sp = linux_registers_sp(&t->registers);
        if (t->reserved || t->tid <= 1 || t->tid > INT32_MAX || (!i && t->tid != worker->pid) ||
            (t->mask & reserved_signals) || !sp ||
            !guest_memory_prefix(&memory->guest, (GuestAddress){sp - 1}, 1, GUEST_WRITE) ||
            !guest_memory_prefix(&memory->guest, (GuestAddress){t->registers.pc}, 1, GUEST_EXEC) ||
            (t->registers.tls && !guest_memory_prefix(&memory->guest, (GuestAddress){t->registers.tls}, 1, 0)) ||
            (t->clear_tid && ((t->clear_tid & 3) ||
             guest_memory_prefix(&memory->guest, (GuestAddress){t->clear_tid}, sizeof(uint32_t), GUEST_WRITE)
                 != sizeof(uint32_t))))
            return -EINVAL;
    }
    *detail = "guest descriptors";
    DiskFd *fds = malloc((size_t)fd_bytes);
    if (fd_bytes && !fds) return -ENOMEM;
    error = read_worker_metadata(index, fds, (size_t)fd_bytes, cursor);
    if (!error) error = load_fds(fds, process.fds);
    free(fds);
    if (error) return error;
    *detail = "blocked thread";
    for (unsigned i = 0; i < worker->threads; ++i)
        if ((error = validate_wait(&threads[i].wait, &memory->guest))) return error;
    guest_fd_set_limit(&vmia_linux_files.table, (int)process.fd_limit);
    strcpy(vmia_linux_files.cwd, process.cwd);
    strcpy(vmia_linux_files.vfs.exe_path, process.exe);
    memcpy(vmia_linux_files.vfs.cmdline, process.command, process.command_size);
    vmia_linux_files.vfs.cmdline_len = process.command_size;
    umask((mode_t)process.mask);
    if (image_remote) {
        *detail = "start S3 pager";
        return linux_s3_pager_start(page_read_failed);
    }
    return 0;
}
